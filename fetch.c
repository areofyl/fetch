#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <time.h>
#include <limits.h>
#include <ctype.h>
#include <errno.h>
#include <locale.h>
#include <wchar.h>

// The --nggyu picture. Included up here so the layout can use its dimensions.
#include "rickroll.h"

#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/mount.h>
#ifndef LEGACY_IOKIT
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/ps/IOPSKeys.h>
#endif
#include <CoreFoundation/CoreFoundation.h>
#endif


static struct termios orig_termios;
static int termios_saved = 0;

enum v_alignment {
  V_ALIGN_TOP,
  V_ALIGN_CENTER,
  V_ALIGN_BOTTOM
};
enum h_alignment {
  H_ALIGN_LEFT,
  H_ALIGN_CENTER,
  H_ALIGN_RIGHT
};

static void cleanup(void) {
  if (termios_saved)
    tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);
  printf("\033[?1002l\033[?1006l\033[?25h");
  fflush(stdout);
}

static void handle_signal(int sig) {
  (void)sig;
  cleanup();
  _exit(0);
}

static volatile sig_atomic_t term_resized = 0;

static void handle_winch(int sig) {
  (void)sig;
  term_resized = 1;
}

static void get_term_size(int *rows, int *cols) {
  struct winsize ws;
  *rows = 0;
  *cols = 0;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
    if (ws.ws_row > 0)
      *rows = ws.ws_row;
    if (ws.ws_col > 0)
      *cols = ws.ws_col;
  }
}

#define ANIM_WIDTH 60
#define MAX_HEIGHT 200
#define GAP 2

static int render_height = 36;
static int logo_height = 36;        // rows the logo may span (<= render_height)
static int anim_width = ANIM_WIDTH; // canvas columns, shrinks on narrow terminals
static int layout_stacked = 0;      // info below the logo instead of beside it
static int info_clip_cols = -1;     // clip info lines to this many visible columns
static int stacked_info_rows = 0;   // info lines shown in stacked layout
static int term_cols = 0;
static int term_rows = 0;
#define PI 3.14159265f
#ifndef FETCH_VERSION
#define FETCH_VERSION "dev"
#endif

static int parse_number(const char *option, const char *text, float min,
                        float max, float *out) {
  char *end;
  errno = 0;
  float value = strtof(text, &end);
  if (end == text || *end || errno == ERANGE || !isfinite(value) ||
      value < min || value > max) {
    fprintf(stderr, "fetch: %s requires a finite number from %g to %g (got '%s')\n",
            option, min, max, text);
    return 0;
  }
  *out = value;
  return 1;
}

static int parse_integer(const char *option, const char *text, int min,
                         int max, int *out) {
  char *end;
  errno = 0;
  long value = strtol(text, &end, 10);
  if (end == text || *end || errno == ERANGE || value < min || value > max) {
    fprintf(stderr, "fetch: %s requires an integer from %d to %d (got '%s')\n",
            option, min, max, text);
    return 0;
  }
  *out = (int)value;
  return 1;
}

// --- UTF-8 helpers ---

// Returns byte length of a UTF-8 sequence from its leading byte
static int utf8_char_len(unsigned char c) {
  if (c < 0x80)
    return 1;
  if ((c & 0xE0) == 0xC0)
    return 2;
  if ((c & 0xF0) == 0xE0)
    return 3;
  if ((c & 0xF8) == 0xF0)
    return 4;
  return 1; // invalid, treat as 1
}

static int printable_utf8_len(const char *p) {
  unsigned char c = (unsigned char)p[0];
  if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xc2) || c > 0xf4)
    return 0;
  int len = utf8_char_len(c);
  for (int i = 1; i < len; i++)
    if (((unsigned char)p[i] & 0xc0) != 0x80)
      return 0;
  unsigned char second = (unsigned char)p[1];
  if ((c == 0xc2 && second < 0xa0) || (c == 0xe0 && second < 0xa0) ||
      (c == 0xed && second >= 0xa0) || (c == 0xf0 && second < 0x90) ||
      (c == 0xf4 && second >= 0x90))
    return 0;
  return len;
}

// Skip past an ANSI escape sequence (ESC [ ... letter)
// Returns number of bytes to skip, or 0 if not an escape
static int skip_ansi(const char *p) {
  if (p[0] != '\033' || p[1] != '[')
    return 0;
  int i = 2;
  while (p[i] && ((p[i] >= '0' && p[i] <= '9') || p[i] == ';'))
    i++;
  if (p[i])
    i++; // skip the final letter
  return i;
}

// Keep text and SGR colors, not terminal commands or malformed UTF-8.
static void sanitize_text(char *text) {
  char *out = text;
  const char *p = text;
  while (*p) {
    int a = skip_ansi(p);
    int len = a && p[a - 1] == 'm' ? a : printable_utf8_len(p);
    if (!len) {
      p++;
      continue;
    }
    memmove(out, p, len);
    out += len;
    p += len;
  }
  *out = '\0';
}

static int append_escape_digit(int number, char digit) {
  int value = digit - '0';
  return number > (INT_MAX - value) / 10 ? INT_MAX : number * 10 + value;
}

// Strip a trailing " (...)" documentation hint, e.g. from a config value
// like "white (red, green, yellow, ...)" -> "white". Also trims any
// trailing whitespace left after the cut.
static void strip_inline_hint(char *val) {
  char *paren = strstr(val, " (");
  if (paren)
    *paren = '\0';
  int len = strlen(val);
  while (len > 0 && (val[len - 1] == ' ' || val[len - 1] == '\t')) {
    val[len - 1] = '\0';
    len--;
  }
}

// Visible columns of a string, ignoring ANSI escapes (codepoint = 1 column)
static int visible_width(const char *s) {
  int w = 0;
  while (*s) {
    int a = skip_ansi(s);
    if (a) {
      s += a;
      continue;
    }
    int len = utf8_char_len((unsigned char)*s);
    while (len > 0 && *s) {
      s++;
      len--;
    }
    w++;
  }
  return w;
}

// Copy s into p clipped to max_cols visible columns (ANSI passes through,
// max_cols < 0 = no limit). Appends a reset if the clip cut a color short.
static char *emit_clipped(char *p, char *end, const char *s, int max_cols) {
  // first pass: measure visible width to know if we need to clip
  int total_w = visible_width(s);
  int need_clip = (max_cols >= 0 && total_w > max_cols);
  int limit = max_cols;
  if (need_clip && max_cols >= 6)
    limit = max_cols - 3; // leave room for "..."

  int w = 0, had_ansi = 0;
  while (*s && p + 8 < end) {
    int a = skip_ansi(s);
    if (a) {
      if (p + a + 8 >= end)
        break;
      memcpy(p, s, a);
      p += a;
      s += a;
      had_ansi = 1;
      continue;
    }
    if (limit >= 0 && w >= limit)
      break;
    int len = utf8_char_len((unsigned char)*s);
    int actual = 0;
    while (actual < len && s[actual])
      actual++;
    memcpy(p, s, actual);
    p += actual;
    s += actual;
    w++;
  }
  if (need_clip && max_cols >= 6 && p + 3 < end) {
    memcpy(p, "...", 3);
    p += 3;
  }
  if (had_ansi && need_clip && p + 4 < end) {
    memcpy(p, "\033[0m", 4);
    p += 4;
  }
  return p;
}

// Built-in ramps. The ASCII one bottoms out at '.' and ',', so dimly lit parts
// of the logo turn into scattered specks and the shape reads as half there.
// The block ramp keeps ink in every cell it covers, so the silhouette stays
// solid no matter how the light falls.
#define RAMP_ASCII ".,-~:;=!*#$@"
#define RAMP_BLOCKS "░▒▓█"

// Coverage is sampled on a grid finer than the character cell and collapsed
// into one glyph, which puts the silhouette edge on a fraction of a cell
// instead of snapping it to the character grid. 1x1 is the plain path, 2x2
// picks a quadrant, 2x3 a block sextant.
#define MAX_SUB_ROWS 3
#define MAX_SUB_COLS 2
static int sub_rows = 1;
static int sub_cols = 1;

// Quadrants by coverage mask, bit 0 top-left through bit 3 bottom-right
static const char *const quadrant_glyphs[16] = {" ", "▘", "▝", "▀", "▖", "▌",
                                                "▞", "▛", "▗", "▚", "▐", "▜",
                                                "▄", "▙", "▟", "█"};

// Sextants run U+1FB00..U+1FB3B in mask order (bit 0 top-left through bit 5
// bottom-right), skipping the two masks Unicode already had as half blocks.
// Too new for most fonts, though kitty, Ghostty, foot and WezTerm draw the
// legacy computing block themselves.
static char sextant_glyphs[64][5];

static void build_sextant_glyphs(void) {
  for (int mask = 1; mask < 63; mask++) {
    if (mask == 21 || mask == 42) {
      strcpy(sextant_glyphs[mask], mask == 21 ? "▌" : "▐");
      continue;
    }
    unsigned cp = 0x1FB00u + mask - 1 - (mask > 21) - (mask > 42);
    char *g = sextant_glyphs[mask];
    g[0] = (char)(0xF0 | (cp >> 18));
    g[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    g[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    g[3] = (char)(0x80 | (cp & 0x3F));
    g[4] = '\0';
  }
}

// Parse a UTF-8 string into individual codepoints
#define MAX_SHADING 64
static char shading_chars[MAX_SHADING][5];
static int shading_widths[MAX_SHADING];
static int shading_count = 0;

static void parse_shading(const char *str) {
  shading_count = 0;
  const char *p = str;
  while (*p && shading_count < MAX_SHADING) {
    int len = printable_utf8_len(p);
    if (!len) {
      p++;
      continue;
    }
    wchar_t wc;
    mbstate_t state = {0};
    size_t decoded = mbrtowc(&wc, p, len, &state);
    int width = decoded == (size_t)len ? wcwidth(wc) : -1;
    if (width < 1 || width > 2) {
      p += len;
      continue;
    }
    shading_widths[shading_count] = width;
    memcpy(shading_chars[shading_count], p, len);
    shading_chars[shading_count][len] = '\0';
    shading_count++;
    p += len;
  }
  if (shading_count == 0) {
    // Fallback
    strcpy(shading_chars[0], ".");
    shading_widths[0] = 1;
    shading_count = 1;
  }
}

// mode is ascii/blocks/sextants, or NULL for the ascii default. The sub-cell
// modes are opt-in: ascii is the look, not a fallback. chars overrides the
// mode's ramp with a literal one. Returns 0 on an unknown mode.
static int select_shading(const char *mode, const char *chars) {
  if (!mode)
    mode = "ascii";
  if (strcmp(mode, "sextants") == 0) {
    sub_cols = 2;
    sub_rows = 3;
    build_sextant_glyphs();
  } else if (strcmp(mode, "blocks") == 0) {
    sub_cols = 2;
    sub_rows = 2;
  } else if (strcmp(mode, "ascii") != 0) {
    return 0;
  }
  if (chars)
    parse_shading(chars);
  else
    parse_shading(strcmp(mode, "ascii") == 0 ? RAMP_ASCII : RAMP_BLOCKS);
  return 1;
}

#ifdef __APPLE__
static int sysctl_str(const char *name, char *out, int maxlen) {
  size_t len = maxlen - 1;
  if (sysctlbyname(name, out, &len, NULL, 0) == 0) {
    out[len] = '\0';
    return 1;
  }
  return 0;
}

static long sysctl_long(const char *name) {
  long val = 0;
  size_t len = sizeof(val);
  if (sysctlbyname(name, &val, &len, NULL, 0) == 0)
    return val;
  return 0;
}

static int sysctl_int(const char *name) {
  int val = 0;
  size_t len = sizeof(val);
  if (sysctlbyname(name, &val, &len, NULL, 0) == 0)
    return val;
  return 0;
}
#endif

// --- Logo storage (codepoint-aware) ---

#define MAX_LOGO_ROWS 64
#define MAX_LOGO_COLS 128
// Raw byte data
static char logo_data[MAX_LOGO_ROWS][512];
// Parsed per-cell codepoints
static char logo_cells[MAX_LOGO_ROWS][MAX_LOGO_COLS][5];
static int logo_cell_color[MAX_LOGO_ROWS]
                          [MAX_LOGO_COLS]; // ANSI fg color per cell
static int logo_cell_counts[MAX_LOGO_ROWS];
static int logo_rows = 0;
static int logo_cols = 0;
static int logo_has_ansi = 0;

// Process a logo row: split into codepoints, extracting ANSI colors
static void process_logo_row(int row) {
  const char *p = logo_data[row];
  int col = 0;
  int cur_color = 0;
  while (*p && col < MAX_LOGO_COLS) {
    // Parse ANSI escapes for color info
    if (p[0] == '\033' && p[1] == '[') {
      int i = 2;
      // Extract foreground color from SGR params
      int num = 0, has_num = 0;
      while (p[i] && ((p[i] >= '0' && p[i] <= '9') || p[i] == ';')) {
        if (p[i] >= '0' && p[i] <= '9') {
          num = append_escape_digit(num, p[i]);
          has_num = 1;
        } else if (p[i] == ';') {
          if (has_num && ((num >= 30 && num <= 37) || num == 39 ||
                          (num >= 90 && num <= 97)))
            cur_color = num;
          if (has_num && num == 1)
            ; // bold flag — ignored; colors are always output bold
          if (has_num && (num == 0 || num == 22))
            cur_color = 0;
          num = 0;
          has_num = 0;
        }
        i++;
      }
      if (has_num &&
          ((num >= 30 && num <= 37) || num == 39 || (num >= 90 && num <= 97)))
        cur_color = num;
      if (has_num && num == 0)
        cur_color = 0;
      if (p[i])
        i++;
      if (cur_color > 0)
        logo_has_ansi = 1;
      p += i;
      continue;
    }
    int len = utf8_char_len((unsigned char)*p);
    int actual = 0;
    while (actual < len && p[actual])
      actual++;
    memcpy(logo_cells[row][col], p, actual);
    logo_cells[row][col][actual] = '\0';
    logo_cell_color[row][col] = cur_color;
    col++;
    p += actual;
  }
  logo_cell_counts[row] = col;
  if (col > logo_cols)
    logo_cols = col;
}

// Process all loaded logo rows
static void process_logo(void) {
  logo_cols = 0;
  for (int r = 0; r < logo_rows; r++)
    process_logo_row(r);
}

// --- char_weight for UTF-8 codepoints ---

static float char_weight_utf8(const char *ch) {
  // Single-byte ASCII
  if ((unsigned char)ch[0] < 0x80) {
    switch (ch[0]) {
    case 'M':
      return 1.00f;
    case 'N':
      return 0.88f;
    case 'm':
      return 0.76f;
    case 'd':
      return 0.66f;
    case 'h':
      return 0.56f;
    case 'b':
      return 0.56f;
    case 'y':
      return 0.46f;
    case 'o':
      return 0.38f;
    case 'n':
      return 0.38f;
    case 's':
      return 0.30f;
    case '+':
      return 0.22f;
    case ':':
      return 0.18f;
    case '=':
      return 0.22f;
    case '-':
      return 0.14f;
    case '`':
      return 0.08f;
    case '.':
      return 0.10f;
    case '/':
      return 0.12f;
    case '\'':
      return 0.06f;
    case ' ':
      return 0.0f;
    default:
      // Generic: uppercase heavy, lowercase medium, punct light
      if (ch[0] >= 'A' && ch[0] <= 'Z')
        return 0.80f;
      if (ch[0] >= 'a' && ch[0] <= 'z')
        return 0.50f;
      if (ch[0] >= '0' && ch[0] <= '9')
        return 0.40f;
      return 0.15f;
    }
  }

  // Multi-byte UTF-8: compare raw bytes for common block elements
  // Full block U+2588: E2 96 88
  if (memcmp(ch, "\xe2\x96\x88", 3) == 0)
    return 1.00f;
  // Dark shade U+2593: E2 96 93
  if (memcmp(ch, "\xe2\x96\x93", 3) == 0)
    return 0.75f;
  // Medium shade U+2592: E2 96 92
  if (memcmp(ch, "\xe2\x96\x92", 3) == 0)
    return 0.50f;
  // Light shade U+2591: E2 96 91
  if (memcmp(ch, "\xe2\x96\x91", 3) == 0)
    return 0.25f;

  // Half blocks (U+2580-258F)
  // Upper half U+2580: E2 96 80
  if (memcmp(ch, "\xe2\x96\x80", 3) == 0)
    return 0.50f;
  // Lower half U+2584: E2 96 84
  if (memcmp(ch, "\xe2\x96\x84", 3) == 0)
    return 0.50f;
  // Left half U+258C: E2 96 8C
  if (memcmp(ch, "\xe2\x96\x8c", 3) == 0)
    return 0.50f;
  // Right half U+2590: E2 96 90
  if (memcmp(ch, "\xe2\x96\x90", 3) == 0)
    return 0.50f;

  // 3/4 blocks
  // U+259B ▛: E2 96 9B
  if (memcmp(ch, "\xe2\x96\x9b", 3) == 0)
    return 0.75f;
  // U+259C ▜: E2 96 9C
  if (memcmp(ch, "\xe2\x96\x9c", 3) == 0)
    return 0.75f;
  // U+2599 ▙: E2 96 99
  if (memcmp(ch, "\xe2\x96\x99", 3) == 0)
    return 0.75f;
  // U+259F ▟: E2 96 9F
  if (memcmp(ch, "\xe2\x96\x9f", 3) == 0)
    return 0.75f;

  // 1/4 blocks
  // U+2596 ▖: E2 96 96
  if (memcmp(ch, "\xe2\x96\x96", 3) == 0)
    return 0.25f;
  // U+2597 ▗: E2 96 97
  if (memcmp(ch, "\xe2\x96\x97", 3) == 0)
    return 0.25f;
  // U+2598 ▘: E2 96 98
  if (memcmp(ch, "\xe2\x96\x98", 3) == 0)
    return 0.25f;
  // U+259D ▝: E2 96 9D
  if (memcmp(ch, "\xe2\x96\x9d", 3) == 0)
    return 0.25f;

  // Box drawing chars (U+2500-257F): E2 94 xx / E2 95 xx
  if ((unsigned char)ch[0] == 0xe2 &&
      ((unsigned char)ch[1] == 0x94 || (unsigned char)ch[1] == 0x95))
    return 0.20f;

  // Braille (U+2800-28FF): E2 A0-A3 xx
  if ((unsigned char)ch[0] == 0xe2 && (unsigned char)ch[1] >= 0xa0 &&
      (unsigned char)ch[1] <= 0xa3) {
    // Decode the eight-dot pattern; UTF-8 continuation bits aren't dots.
    unsigned char b = (((unsigned char)ch[1] & 0x03) << 6) |
                      ((unsigned char)ch[2] & 0x3f);
    int dots = 0;
    while (b) {
      dots += b & 1;
      b >>= 1;
    }
    return dots / 8.0f;
  }

  // Default for unknown multi-byte: treat as medium fill
  return 0.30f;
}

static char file_distro[64] = "";

static int load_logo_file(void) {
  char path[512];
  const char *home = getenv("HOME");
  if (!home)
    return 0;
  snprintf(path, sizeof(path), "%s/.config/fetch/logo.txt", home);
  FILE *fp = fopen(path, "r");
  if (!fp)
    return 0;

  char buf[512];
  while (logo_rows < MAX_LOGO_ROWS && fgets(buf, sizeof(buf), fp)) {
    int len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
      buf[--len] = '\0';
    if (logo_rows == 0 && strncmp(buf, "# distro:", 9) == 0) {
      char *val = buf + 9;
      while (*val == ' ')
        val++;
      strncpy(file_distro, val, sizeof(file_distro) - 1);
      continue;
    }
    if (len == 0 && logo_rows == 0)
      continue;
    memcpy(logo_data[logo_rows], buf, len + 1);
    logo_rows++;
  }
  fclose(fp);
  while (logo_rows > 0 && logo_data[logo_rows - 1][0] == '\0')
    logo_rows--;
  return logo_rows > 0;
}

// Check if an ANSI escape is a cursor movement (not a color/SGR escape)
static int is_cursor_escape(const char *p) {
  if (p[0] != '\033' || p[1] != '[')
    return 0;
  int i = 2;
  while (p[i] && ((p[i] >= '0' && p[i] <= '9') || p[i] == ';'))
    i++;
  return (p[i] && p[i] != 'm');
}

// Try loading a logo from fastfetch colored output
static int load_logo_ff_colored(const char *name) {
  int output[2];
  if (pipe(output) < 0)
    return 0;
  FILE *fp = fdopen(output[0], "r");
  if (!fp) {
    close(output[0]);
    close(output[1]);
    return 0;
  }
  pid_t pid = fork();
  if (pid < 0) {
    fclose(fp);
    close(output[1]);
    return 0;
  }
  if (pid == 0) {
    close(output[0]);
    if (dup2(output[1], STDOUT_FILENO) < 0)
      _exit(127);
    if (output[1] != STDOUT_FILENO)
      close(output[1]);
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd < 0 || dup2(null_fd, STDERR_FILENO) < 0)
      _exit(127);
    if (null_fd != STDERR_FILENO)
      close(null_fd);
    char *const args[] = {"fastfetch", "-c", "none", "-l", (char *)name,
                          "-s", "break", "--pipe", "false", NULL};
    execvp(args[0], args);
    _exit(127);
  }
  close(output[1]);

  char buf[512];
  while (logo_rows < MAX_LOGO_ROWS && fgets(buf, sizeof(buf), fp)) {
    int len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
      buf[--len] = '\0';

    // Find last SGR escape end before any cursor movement (marks end of logo content)
    int truncated = 0;
    int last_sgr_end = -1;
    for (int i = 0; i < len - 2; i++) {
      if (is_cursor_escape(&buf[i])) {
        int cut = i;
        // If we found a previous complete SGR, cut after it (keep the color reset)
        if (last_sgr_end >= 0)
          cut = last_sgr_end;
        buf[cut] = '\0';
        len = cut;
        truncated = 1;
        break;
      }
      // Track end positions of SGR sequences
      if (buf[i] == '\033' && buf[i + 1] == '[') {
        int j = i + 2;
        while (buf[j] && ((buf[j] >= '0' && buf[j] <= '9') || buf[j] == ';'))
          j++;
        if (buf[j] == 'm') {
          last_sgr_end = j + 1;
          i = j;
        }
      }
    }

    if (len == 0 && logo_rows == 0)
      continue;
    if (len == 0 && truncated)
      break;

    memcpy(logo_data[logo_rows], buf, len + 1);
    logo_rows++;
  }
  fclose(fp);
  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}

  while (logo_rows > 0 && logo_data[logo_rows - 1][0] == '\0')
    logo_rows--;
  return logo_rows > 0;
}

// Fallback: load from --print-logos (no colors, but works on older fastfetch)
static int load_logo_ff_plain(const char *name) {
  FILE *fp = popen("fastfetch -c none --print-logos 2>/dev/null", "r");
  if (!fp)
    return 0;

  char buf[512];
  int found = 0;
  int name_len = strlen(name);

  while (fgets(buf, sizeof(buf), fp)) {
    int len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
      buf[--len] = '\0';

    if (!found) {
      if (len > 0 && len <= name_len + 1 && buf[len - 1] == ':') {
        buf[len - 1] = '\0';
        if (strcasecmp(buf, name) == 0)
          found = 1;
      }
      continue;
    }

    // Detect next logo header
    if (len > 1 && len < 40 && buf[len - 1] == ':' && logo_rows > 0 &&
        ((buf[0] >= 'A' && buf[0] <= 'Z') ||
         (buf[0] >= 'a' && buf[0] <= 'z'))) {
      int is_header = 1;
      for (int i = 0; i < len; i++) {
        if (buf[i] == '\033') {
          is_header = 0;
          break;
        }
      }
      if (is_header)
        break;
    }

    if (logo_rows >= MAX_LOGO_ROWS)
      break;

    memcpy(logo_data[logo_rows], buf, len + 1);
    logo_rows++;
  }
  pclose(fp);

  while (logo_rows > 0 && logo_data[logo_rows - 1][0] == '\0')
    logo_rows--;
  return logo_rows > 0;
}

static int load_logo_fastfetch(const char *name) {
  // Try colored output first (modern fastfetch)
  if (load_logo_ff_colored(name))
    return 1;
  // Fall back to --print-logos (older fastfetch, no colors)
  return load_logo_ff_plain(name);
}

// Parse a value from os-release, stripping quotes and newlines
static int parse_os_release_val(const char *buf, int prefix_len, char *out,
                                int maxlen) {
  int len = strlen(buf);
  char tmp[256];
  if (len - prefix_len >= (int)sizeof(tmp))
    return 0;
  memcpy(tmp, buf + prefix_len, len - prefix_len + 1);
  len = strlen(tmp);
  while (len > 0 && (tmp[len - 1] == '\n' || tmp[len - 1] == '\r'))
    tmp[--len] = '\0';
  char *val = tmp;
  if (*val == '"')
    val++;
  len = strlen(val);
  if (len > 0 && val[len - 1] == '"')
    val[--len] = '\0';
  if (len > 0 && len < maxlen) {
    memcpy(out, val, len + 1);
    return 1;
  }
  return 0;
}

// Try to detect distro using fastfetch --json first (it's smarter than
// os-release, e.g. it detects Proxmox even though ID=debian).
// Falls back to /etc/os-release if fastfetch isn't available.
static char distro_id_like[64] = "";

static int detect_distro_fastfetch(char *out, int maxlen) {
  FILE *fp = popen("fastfetch -c none --json 2>/dev/null", "r");
  if (!fp)
    return 0;
  char buf[1024];
  int found_os = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    // Look for "id": "..." after "type": "OS"
    if (strstr(buf, "\"OS\""))
      found_os = 1;
    if (found_os) {
      char *id_pos = strstr(buf, "\"id\"");
      if (id_pos) {
        // Extract value: "id": "gentoo"
        char *colon = strchr(id_pos, ':');
        if (colon) {
          char *q1 = strchr(colon, '"');
          if (q1) {
            q1++;
            char *q2 = strchr(q1, '"');
            if (q2 && q2 - q1 > 0 && q2 - q1 < maxlen) {
              memcpy(out, q1, q2 - q1);
              out[q2 - q1] = '\0';
              pclose(fp);
              return 1;
            }
          }
        }
      }
      // Also grab idLike
      char *like_pos = strstr(buf, "\"idLike\"");
      if (like_pos) {
        char *colon = strchr(like_pos, ':');
        if (colon) {
          char *q1 = strchr(colon, '"');
          if (q1) {
            q1++;
            char *q2 = strchr(q1, '"');
            if (q2 && q2 - q1 > 0 && q2 - q1 < (int)sizeof(distro_id_like)) {
              memcpy(distro_id_like, q1, q2 - q1);
              distro_id_like[q2 - q1] = '\0';
            }
          }
        }
      }
    }
  }
  pclose(fp);
  return 0;
}

static int detect_distro_os_release(char *out, int maxlen) {
  FILE *fp = fopen("/etc/os-release", "r");
  if (!fp)
    return 0;
  char buf[256];
  int found_id = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    if (!found_id && strncmp(buf, "ID=", 3) == 0) {
      found_id = parse_os_release_val(buf, 3, out, maxlen);
    } else if (strncmp(buf, "ID_LIKE=", 8) == 0) {
      parse_os_release_val(buf, 8, distro_id_like, sizeof(distro_id_like));
    }
  }
  fclose(fp);
  return found_id;
}

static int detect_distro(char *out, int maxlen) {
#ifdef __APPLE__
  if (detect_distro_fastfetch(out, maxlen))
    return 1;
  FILE *fp = popen("sw_vers -productName 2>/dev/null", "r");
  if (fp) {
    char buf[64];
    if (fgets(buf, sizeof(buf), fp)) {
      int len = strlen(buf);
      while (len > 0 && (buf[len-1]=='\n'||buf[len-1]=='\r')) buf[--len]='\0';
      if (len > 0 && len < maxlen) { memcpy(out, buf, len+1); pclose(fp); return 1; }
    }
    pclose(fp);
  }
  strncpy(out, "macos", maxlen-1);
  return 1;
#else
  if (detect_distro_fastfetch(out, maxlen))
    return 1;
  return detect_distro_os_release(out, maxlen);
#endif
}

static void load_default_logo(void) {
  static const char *gentoo[] = {
      "         -/oyddmdhs+:.            ",
      "     -odNMMMMMMMMNNmhy+-`         ",
      "   -yNMMMMMMMMMMMNNNmmdhy+-       ",
      " `omMMMMMMMMMMMMNmdmmmmddhhy/`    ",
      " omMMMMMMMMMMMNhhyyyohmdddhhhdo`  ",
      ".ydMMMMMMMMMMdhs++so/smdddhhhhdm+`",
      " oyhdmNMMMMMMMNdyooydMddddhhhhyhNd.",
      "  :oyhhdNNMMMMMMMNNMMMdddhhhhhyymMh",
      "    .:+sydNMMMMMNNMMMMdddhhhhhhmMmy",
      "       /mMMMMMMNNNMMMdddhhhhhmMNhs:",
      "    `oNMMMMMMMNNNMMMddddhhdmMNhs+` ",
      "  `sNMMMMMMMMNNNMMMdddddmNMmhs/.   ",
      " /NMMMMMMMMNNNNMMMdddmNMNdso:`     ",
      "+MMMMMMMNNNNNMMMMdMNMNdso/-        ",
      "yMMNNNNNNNMMMMMNNMmhs+/-`          ",
      "/hMMNNNNNNNNMNdhs++/-`             ",
      "`/ohdmmddhys+++/:.`                ",
      "  `-//////:--.                     ",
  };
  logo_rows = 18;
  for (int i = 0; i < logo_rows; i++) {
    int len = strlen(gentoo[i]);
    memcpy(logo_data[i], gentoo[i], len + 1);
  }
}

// Headroom for the opt-in sub-cell modes, which sample a finer grid and so
// need more points to fill it: sextants at --size 3 land near 150k
#define MAX_POINTS 200000
static float PX[MAX_POINTS], PY[MAX_POINTS], PZ[MAX_POINTS];
static float NX[MAX_POINTS], NY[MAX_POINTS], NZ[MAX_POINTS];
static int PCOLOR[MAX_POINTS];
static int POINT_COUNT = 0;

// Fastfetch output storage
#define MAX_FETCH_LINES 32
#define MAX_LINE_LEN 512
static char fetch_lines[MAX_FETCH_LINES][MAX_LINE_LEN];
static int fetch_line_count = 0;

// --- Config ---
enum {
  F_OS,
  F_HOST,
  F_KERNEL,
  F_UPTIME,
  F_PACKAGES,
  F_SHELL,
  F_DISPLAY,
  F_WM,
  F_DISPLAYMANAGER,
  F_THEME,
  F_ICONS,
  F_FONT,
  F_CURSOR,
  F_TERMINAL,
  F_CPU,
  F_GPU,
  F_MEMORY,
  F_SWAP,
  F_DISK,
  F_IP,
  F_BATTERY,
  F_POWERPROFILE,
  F_LOCALE,
  F_COLORS,
  F_COUNT
};

#define F_SEPARATOR F_COUNT
#define F_CUSTOM_BASE (F_COUNT + 1)
#define MAX_CUSTOM 16
#define MAX_FIELDS (F_COUNT + MAX_CUSTOM + 16)

static int field_enabled[F_COUNT];
static int field_order[MAX_FIELDS];
static int field_line[F_COUNT]; // line index for each field (-1 if not shown)
static int current_field = -1;  // which field is currently being gathered
static int field_count = 0;
static char custom_label[MAX_CUSTOM][64];
static char custom_value[MAX_CUSTOM][256];
static int custom_count = 0;
static int is_refresh_pass = 0;     // 1 during the animation refresh tick
static char label_color[32] = "35"; // default magenta
static int config_height = 0;       // 0 = auto (match info lines)
static float size_scale = 1.0f;
static float config_speed = 0.0f;
static int config_speed_set = 0;
static int config_spin_x = -1;    // -1 = use flag/default
static int config_spin_y = -1;
static int config_spin_z = -1;
static int config_box = 0;        // 0 = off (default), 1 = on
static int config_show_title = 1;
static char config_shading[128] = "";
static char config_shading_mode[16] = "";
static char config_separator[8] = "-";
static float config_depth = 1.0f;
static int depth_user_set = 0;
// Give outline cells side walls (flat, gear-like logos)
static int config_solid_edges = 0;
static char config_logo_outer[32] = "";
static char config_logo_inner[32] = "";
#define MAX_EXTRA_DISKS 8
static char extra_disks[MAX_EXTRA_DISKS][128];
static int extra_disk_count = 0;
static enum v_alignment config_v_alignment = V_ALIGN_TOP;
static enum h_alignment config_h_alignment = H_ALIGN_LEFT;

// Light direction presets
static float light_x = 0.4082f, light_y = 0.8165f, light_z = -0.4082f;

static const struct {
  const char *name;
  int id;
} field_map[] = {{"os", F_OS},
                 {"host", F_HOST},
                 {"kernel", F_KERNEL},
                 {"uptime", F_UPTIME},
                 {"packages", F_PACKAGES},
                 {"shell", F_SHELL},
                 {"display", F_DISPLAY},
                 {"wm", F_WM},
                 {"displaymanager", F_DISPLAYMANAGER},
                 {"theme", F_THEME},
                 {"icons", F_ICONS},
                 {"font", F_FONT},
                 {"cursor", F_CURSOR},
                 {"terminal", F_TERMINAL},
                 {"cpu", F_CPU},
                 {"gpu", F_GPU},
                 {"memory", F_MEMORY},
                 {"swap", F_SWAP},
                 {"disk", F_DISK},
                 {"ip", F_IP},
                 {"battery", F_BATTERY},
                 {"powerprofile", F_POWERPROFILE},
                 {"locale", F_LOCALE},
                 {"colors", F_COLORS},
                 {NULL, 0}};

static void config_defaults(void) {
  // Default order
  int defaults[] = {
      F_OS,     F_HOST,  F_KERNEL, F_UPTIME,  F_PACKAGES, F_SHELL,    F_DISPLAY,
      F_WM,     F_THEME, F_ICONS,  F_FONT,    F_CURSOR,   F_TERMINAL, F_CPU,
      F_GPU,    F_MEMORY, F_SWAP,  F_DISK,    F_IP,       F_BATTERY,  F_LOCALE,
      F_COLORS};
  field_count = sizeof(defaults) / sizeof(defaults[0]);
  for (int i = 0; i < field_count; i++) {
    field_order[i] = defaults[i];
    field_enabled[defaults[i]] = 1;
  }
}

static void set_config_color(const char *key, const char *value, char *out,
                             size_t size, int escape) {
  static const char *names[] = {
      "red", "green", "yellow", "blue", "magenta", "cyan", "white"};
  static const char *codes[] = {"31", "32", "33", "34", "35", "36", "37"};
  const char *code = value;
  for (int i = 0; i < 7; i++)
    if (strcmp(value, names[i]) == 0) {
      code = codes[i];
      break;
    }
  int valid = code[0] && strlen(code) < size - (escape ? 5 : 0);
  for (const char *p = code; valid && *p; p++)
    if ((*p < '0' || *p > '9') && *p != ';')
      valid = 0;
  if (!valid) {
    fprintf(stderr, "fetch: ignoring invalid %s\n", key);
    return;
  }
  snprintf(out, size, escape ? "\033[1;%sm" : "%s", code);
}

static void load_config(void) {
  const char *home = getenv("HOME");
  if (!home)
    return;
  char path[512];
  snprintf(path, sizeof(path), "%s/.config/fetch/config", home);
  FILE *fp = fopen(path, "r");
  if (!fp)
    return;

  // Config file exists — reset defaults, use file order
  for (int i = 0; i < F_COUNT; i++)
    field_enabled[i] = 0;
  field_count = 0;

  char buf[256];
  while (fgets(buf, sizeof(buf), fp)) {
    int len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                       buf[len - 1] == ' '))
      buf[--len] = '\0';
    sanitize_text(buf);
    // Skip comments and empty lines
    char *line = buf;
    while (*line == ' ' || *line == '\t')
      line++;
    if (*line == '#' || *line == '\0')
      continue;

    // Check for key=value settings
    if (strncmp(line, "label_color=", 12) == 0) {
      char *val = line + 12;
      strip_inline_hint(val);
      set_config_color("label_color", val, label_color, sizeof(label_color), 0);
      continue;
    }
    if (strncmp(line, "height=", 7) == 0) {
      char *val = line + 7;
      strip_inline_hint(val);
      parse_integer("height", val, 1, MAX_HEIGHT, &config_height);
      continue;
    }
    if (strncmp(line, "size=", 5) == 0) {
      char *val = line + 5;
      strip_inline_hint(val);
      parse_number("size", val, 0.5f, 5.0f, &size_scale);
      continue;
    }
    if (strncmp(line, "speed=", 6) == 0) {
      char *val = line + 6;
      strip_inline_hint(val);
      if (parse_number("speed", val, -1000.0f, 1000.0f, &config_speed))
        config_speed_set = 1;
      continue;
    }
    if (strncmp(line, "spin=", 5) == 0) {
      char *val = line + 5;
      strip_inline_hint(val);
      config_spin_x = (strchr(val, 'x') || strchr(val, 'X')) ? 1 : 0;
      config_spin_y = (strchr(val, 'y') || strchr(val, 'Y')) ? 1 : 0;
      config_spin_z = (strchr(val, 'z') || strchr(val, 'Z')) ? 1 : 0;
      continue;
    }
    if (strncmp(line, "show_title=", 11) == 0) {
      char *val = line + 11;
      strip_inline_hint(val);
      config_show_title = (strcmp(val, "1") == 0 || strcasecmp(val, "y") == 0 ||
                           strcasecmp(val, "yes") == 0 || strcasecmp(val, "true") == 0);
      continue;
    }
    if (strncmp(line, "box=", 4) == 0) {
      char *val = line + 4;
      strip_inline_hint(val);
      config_box = (strcmp(val, "1") == 0 || strcasecmp(val, "y") == 0 ||
                    strcasecmp(val, "yes") == 0 || strcasecmp(val, "true") == 0)
                       ? 1
                       : 0;
      continue;
    }
    if (strncmp(line, "shading=", 8) == 0) {
      char *val = line + 8; // note: no strip_inline_hint() here to allow freeform shading strings
      strncpy(config_shading, val, sizeof(config_shading) - 1);
      continue;
    }
    if (strncmp(line, "shading_mode=", 13) == 0) {
      char *val = line + 13;
      strip_inline_hint(val);
      strncpy(config_shading_mode, val, sizeof(config_shading_mode) - 1);
      continue;
    }
    if (strncmp(line, "separator=", 10) == 0) {
      char *val = line + 10; // note: no strip_inline_hint() here to allow freeform separator strings
      strncpy(config_separator, val, sizeof(config_separator) - 1);
      continue;
    }
    if (strncmp(line, "depth=", 6) == 0) {
      char *val = line + 6;
      strip_inline_hint(val);
      if (parse_number("depth", val, 0.1f, 10.0f, &config_depth))
        depth_user_set = 1;
      continue;
    }
    if (strncmp(line, "solid_edges=", 12) == 0) {
      char *val = line + 12;
      strip_inline_hint(val);
      config_solid_edges = (strcmp(val, "1") == 0);
      continue;
    }
    if (strncmp(line, "logo_outer=", 11) == 0) {
      char *val = line + 11;
      strip_inline_hint(val);
      set_config_color("logo_outer", val, config_logo_outer,
                       sizeof(config_logo_outer), 1);
      continue;
    }
    if (strncmp(line, "logo_inner=", 11) == 0) {
      char *val = line + 11;
      strip_inline_hint(val);
      set_config_color("logo_inner", val, config_logo_inner,
                       sizeof(config_logo_inner), 1);
      continue;
    }
    if (strncmp(line, "light=", 6) == 0) {
      char *val = line + 6;
      strip_inline_hint(val);
      if (strcmp(val, "top-left") == 0) {
        light_x = 0.41f;
        light_y = 0.82f;
        light_z = -0.41f;
      } else if (strcmp(val, "top-right") == 0) {
        light_x = -0.41f;
        light_y = 0.82f;
        light_z = -0.41f;
      } else if (strcmp(val, "top") == 0) {
        light_x = 0.0f;
        light_y = 0.89f;
        light_z = -0.45f;
      } else if (strcmp(val, "left") == 0) {
        light_x = 0.82f;
        light_y = 0.41f;
        light_z = -0.41f;
      } else if (strcmp(val, "right") == 0) {
        light_x = -0.82f;
        light_y = 0.41f;
        light_z = -0.41f;
      } else if (strcmp(val, "front") == 0) {
        light_x = 0.0f;
        light_y = 0.0f;
        light_z = -1.0f;
      } else if (strcmp(val, "bottom-left") == 0) {
        light_x = 0.41f;
        light_y = -0.82f;
        light_z = -0.41f;
      } else if (strcmp(val, "bottom-right") == 0) {
        light_x = -0.41f;
        light_y = -0.82f;
        light_z = -0.41f;
      }
      continue;
    }

    // disk=/path — add extra mount point
    if (strncasecmp(line, "disk=", 5) == 0) {
      char *path = line + 5; // note: no strip_inline_hint() here to allow spaces in path
      if (*path && extra_disk_count < MAX_EXTRA_DISKS) {
        strncpy(extra_disks[extra_disk_count], path,
                sizeof(extra_disks[0]) - 1);
        extra_disks[extra_disk_count][sizeof(extra_disks[0]) - 1] = '\0';
        extra_disk_count++;
      }
      // also enable disk field if not already
      if (!field_enabled[F_DISK] && field_count < MAX_FIELDS) {
        field_enabled[F_DISK] = 1;
        field_order[field_count++] = F_DISK;
      }
      continue;
    }

    if (strncmp(line, "v_alignment=", 12) == 0) {
      char *val = line + 12;
      strip_inline_hint(val);
      if (strcmp(val, "top") == 0) {
        config_v_alignment = V_ALIGN_TOP;
      } else if (strcmp(val, "center") == 0) {
        config_v_alignment = V_ALIGN_CENTER;
      } else if (strcmp(val, "bottom") == 0) {
        config_v_alignment = V_ALIGN_BOTTOM;
      }
      continue;
    }

    if (strncmp(line, "h_alignment=", 12) == 0) {
      char *val = line + 12;
      strip_inline_hint(val);
      if (strcmp(val, "left") == 0) {
        config_h_alignment = H_ALIGN_LEFT;
      } else if (strcmp(val, "center") == 0) {
        config_h_alignment = H_ALIGN_CENTER;
      } else if (strcmp(val, "right") == 0) {
        config_h_alignment = H_ALIGN_RIGHT;
      }
      continue;
    }

    // Separator: a line of dashes
    if (strcmp(line, "---") == 0) {
      if (field_count < MAX_FIELDS)
        field_order[field_count++] = F_SEPARATOR;
      continue;
    }

    // Custom static field: custom_Label=value
    if (strncmp(line, "custom_", 7) == 0) {
      char *eq = strchr(line + 7, '=');
      if (eq && eq > line + 7 && custom_count < MAX_CUSTOM &&
          field_count < MAX_FIELDS) {
        int llen = (int)(eq - (line + 7));
        if (llen > (int)sizeof(custom_label[0]) - 1)
          llen = (int)sizeof(custom_label[0]) - 1;
        memcpy(custom_label[custom_count], line + 7, llen);
        custom_label[custom_count][llen] = '\0';
        strncpy(custom_value[custom_count], eq + 1,
                sizeof(custom_value[0]) - 1);
        custom_value[custom_count][sizeof(custom_value[0]) - 1] = '\0';
        field_order[field_count++] = F_CUSTOM_BASE + custom_count;
        custom_count++;
      }
      continue;
    }

    // Match field name
    for (int i = 0; field_map[i].name; i++) {
      if (strcasecmp(line, field_map[i].name) == 0) {
        int id = field_map[i].id;
        if (!field_enabled[id] && field_count < MAX_FIELDS) {
          field_enabled[id] = 1;
          field_order[field_count++] = id;
        }
        break;
      }
    }
  }
  fclose(fp);
}

static void add_line(const char *line) {
  if (fetch_line_count >= MAX_FETCH_LINES)
    return;
  strncpy(fetch_lines[fetch_line_count], line, MAX_LINE_LEN - 1);
  fetch_lines[fetch_line_count][MAX_LINE_LEN - 1] = '\0';
  sanitize_text(fetch_lines[fetch_line_count]);
  fetch_line_count++;
}

// Format a labeled info line using the configured label color.
// If the current field already has a line index, update it in place.

static int box_width = 0; // >0 once box_wrap_lines() has run
// Row within a multi-line field during battery and GPU refreshes.
static int refresh_offset = 0;

static void add_info(const char *label, const char *fmt, ...) {
  char val[MAX_LINE_LEN];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(val, sizeof(val), fmt, ap);
  va_end(ap);

  char line[MAX_LINE_LEN];
  snprintf(line, sizeof(line), "\033[1;%sm%s\033[0m: %s", label_color, label,
           val);
  sanitize_text(line);

  // Refresh tick: replace the field's line in place. Initial pass: always
  // append a new line (so gathers that emit multiple rows, like multi-GPU,
  // don't overwrite themselves).
  if (is_refresh_pass && current_field >= 0 && field_line[current_field] >= 0) {
    int idx = field_line[current_field] + refresh_offset;
    // A row can sit past the last line (clipped when the box was built) or
    // on the box's bottom border; there is nothing to update then.
    if (idx >= fetch_line_count - (box_width > 0 ? 1 : 0))
      return;
    if (box_width > 0) {
      int w = visible_width(line);
      int pad = box_width - w;
      if (pad < 0) pad = 0;
      char boxed[MAX_LINE_LEN];
      snprintf(boxed, sizeof(boxed), "\xe2\x94\x82 %s%*s \xe2\x94\x82", line,
               pad, "");
      strncpy(fetch_lines[idx], boxed, MAX_LINE_LEN - 1);
    } else {
      strncpy(fetch_lines[idx], line, MAX_LINE_LEN - 1);
    }
    fetch_lines[idx][MAX_LINE_LEN - 1] = '\0';
    return;
  }
  if (fetch_line_count >= MAX_FETCH_LINES)
    return;
  if (current_field >= 0)
    field_line[current_field] = fetch_line_count;
  add_line(line);
}

// Wrap the info lines (skipping the "user@host" title + separator) in a
// box, fastfetch Caelestia style. Must run once, after all initial
// gather_*() calls, and shifts field_line[] so later live-refresh writes
// (see add_info above) land on the right row.
static void box_wrap_lines(void) {
  int start = config_show_title ? 2 : 0;
  if (start >= fetch_line_count)
    return;

  int max_w = 0;
  for (int i = start; i < fetch_line_count; i++) {
    int w = visible_width(fetch_lines[i]);
    if (w > max_w)
      max_w = w;
  }
  if (max_w > (MAX_LINE_LEN - 16) / 3)
    max_w = (MAX_LINE_LEN - 16) / 3;
  box_width = max_w;

  char content[MAX_FETCH_LINES][MAX_LINE_LEN];
  int content_count = fetch_line_count - start;
  if (content_count > MAX_FETCH_LINES - start - 2)
    content_count = MAX_FETCH_LINES - start - 2;
  for (int i = 0; i < content_count; i++) {
    char *p = emit_clipped(content[i], content[i] + MAX_LINE_LEN - 1,
                           fetch_lines[start + i], max_w);
    *p = '\0';
  }

  char border[MAX_LINE_LEN];
  char *bp = border;
  memcpy(bp, "\xe2\x95\xad", 3); bp += 3; // ╭
  for (int i = 0; i < max_w + 2; i++) { memcpy(bp, "\xe2\x94\x80", 3); bp += 3; } // ─
  memcpy(bp, "\xe2\x95\xae", 3); bp += 3; // ╮
  *bp = '\0';
  strncpy(fetch_lines[start], border, MAX_LINE_LEN - 1);

  int out = start + 1;
  for (int i = 0; i < content_count && out < MAX_FETCH_LINES; i++, out++) {
    int w = visible_width(content[i]);
    int pad = max_w - w;
    if (pad < 0) pad = 0;
    snprintf(fetch_lines[out], MAX_LINE_LEN, "\xe2\x94\x82 %s%*s \xe2\x94\x82",
             content[i], pad, "");
  }

  bp = border;
  memcpy(bp, "\xe2\x95\xb0", 3); bp += 3; // ╰
  for (int i = 0; i < max_w + 2; i++) { memcpy(bp, "\xe2\x94\x80", 3); bp += 3; } // ─
  memcpy(bp, "\xe2\x95\xaf", 3); bp += 3; // ╯
  *bp = '\0';
  if (out < MAX_FETCH_LINES)
    strncpy(fetch_lines[out++], border, MAX_LINE_LEN - 1);

  fetch_line_count = out;

  for (int i = 0; i < F_COUNT; i++)
    if (field_line[i] >= start) {
      if (field_line[i] < start + content_count)
        field_line[i] += 1;
      else
        field_line[i] = -1;
    }
}

// Runs `<bin> --version` and extracts the first version-looking token
// (starting at the first digit). Same extraction strategy as gather_shell().
static void get_cmd_version(const char *bin, char *out, int outlen) {
  out[0] = '\0';
  if (!bin || !bin[0])
    return;
  for (const char *p = bin; *p; p++) {
    char c = *p;
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '/' ||
          c == '_' || c == '-'))
      return;
  }
  char cmd[300];
  snprintf(cmd, sizeof(cmd), "%s --version 2>/dev/null", bin);
  FILE *fp = popen(cmd, "r");
  if (!fp)
    return;
  char buf[256];
  if (fgets(buf, sizeof(buf), fp)) {
    char *ver = buf;
    while (*ver && !(*ver >= '0' && *ver <= '9'))
      ver++;
    if (*ver) {
      int len = 0;
      while (ver[len] && ver[len] != ' ' && ver[len] != '(' &&
             ver[len] != '\n' && len < 30)
        len++;
      memcpy(out, ver, len);
      out[len] = '\0';
    }
  }
  pclose(fp);
}

static void gather_title(void) {
  char user[64] = "";
  char host[64] = "";
  char *login = getlogin();
  if (login)
    strncpy(user, login, sizeof(user) - 1);
  else {
    char *env = getenv("USER");
    if (env)
      strncpy(user, env, sizeof(user) - 1);
  }
  gethostname(host, sizeof(host) - 1);

  char line[MAX_LINE_LEN];
  snprintf(line, sizeof(line), "\033[1;%sm%s\033[0m@\033[1;%sm%s\033[0m",
           label_color, user, label_color, host);
  add_line(line);

  // separator
  int title_len = strlen(user) + 1 + strlen(host);
  char sep[MAX_LINE_LEN];
  int sep_char_len = strlen(config_separator);
  if (sep_char_len == 0)
    sep_char_len = 1;
  int pos = 0;
  for (int i = 0; i < title_len && pos + sep_char_len < MAX_LINE_LEN; i++) {
    memcpy(sep + pos, config_separator, sep_char_len);
    pos += sep_char_len;
  }
  sep[pos] = '\0';
  add_line(sep);
}

static void gather_os(void) {
#ifdef __APPLE__
  char version[64] = "";
  if (sysctl_str("kern.osproductversion", version, sizeof(version))) {
    struct utsname u;
    uname(&u);
    add_info("OS", "macOS %s %s", version, u.machine);
  } else {
    struct utsname u;
    uname(&u);
    add_info("OS", "%s %s", u.sysname, u.machine);
  }
#else
  char pretty[128] = "";
  FILE *fp = fopen("/etc/os-release", "r");
  if (fp) {
    char buf[256];
    while (fgets(buf, sizeof(buf), fp)) {
      if (strncmp(buf, "PRETTY_NAME=", 12) == 0) {
        char *val = buf + 12;
        int len = strlen(val);
        while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r'))
          val[--len] = '\0';
        if (*val == '\'' || *val == '"')
          val++;
        len = strlen(val);
        if (len > 0 && (val[len - 1] == '\'' || val[len - 1] == '"'))
          val[--len] = '\0';
        strncpy(pretty, val, sizeof(pretty) - 1);
        break;
      }
    }
    fclose(fp);
  }
  if (!pretty[0])
    strcpy(pretty, "Linux");

  struct utsname u;
  uname(&u);

  add_info("OS", "%s %s", pretty, u.machine);
#endif
}

// Reads the first line of a small pseudo-file (e.g. under /sys or /proc)
// into out, trimming the trailing newline. Returns 1 on success, 0 if the
// file couldn't be opened or was empty.
static int try_read_first_line(const char *path, char *out, int outlen) {
  out[0] = '\0';
  FILE *fp = fopen(path, "r");
  if (!fp)
    return 0;
  if (fgets(out, outlen, fp)) {
    int len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r'))
      out[--len] = '\0';
  }
  fclose(fp);
  return out[0] != '\0';
}

static void gather_host(void) {
#ifdef __APPLE__
  char model[128] = "";
  if (sysctl_str("hw.model", model, sizeof(model)))
    add_info("Host", "%s", model);
#else
  char model[128] = "";
  char vendor[64] = "";

  // Try device-tree first (ARM/Apple Silicon), then DMI (x86)
  if (!try_read_first_line("/proc/device-tree/model", model, sizeof(model))) {
    if (try_read_first_line("/sys/class/dmi/id/product_name", model, sizeof(model)))
      try_read_first_line("/sys/class/dmi/id/sys_vendor", vendor, sizeof(vendor));
  }

  // Some boards already embed the vendor name in product_name
  // don't duplicate it if so.
  if (vendor[0] && strncasecmp(model, vendor, strlen(vendor)) == 0)
    vendor[0] = '\0';

  if (model[0]) {
    if (vendor[0])
      add_info("Host", "%s %s", vendor, model);
    else
      add_info("Host", "%s", model);
  }
#endif
}

static void gather_kernel(void) {
  struct utsname u;
  uname(&u);
  add_info("Kernel", "%s %s", u.sysname, u.release);
}

static void gather_uptime(void) {
#ifdef __APPLE__
  struct timeval bt;
  size_t len = sizeof(bt);
  if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0) != 0)
    return;
  double secs = difftime(time(NULL), bt.tv_sec);
#else
  FILE *fp = fopen("/proc/uptime", "r");
  if (!fp)
    return;
  double secs = 0;
  if (fscanf(fp, "%lf", &secs) != 1)
    secs = 0;
  fclose(fp);
#endif

  int total = (int)secs;
  int days = total / 86400;
  int hours = (total % 86400) / 3600;
  int mins = (total % 3600) / 60;

  char val[128];
  if (days > 0)
    snprintf(val, sizeof(val), "%d day%s, %d hour%s, %d min%s", days,
             days == 1 ? "" : "s", hours, hours == 1 ? "" : "s", mins,
             mins == 1 ? "" : "s");
  else if (hours > 0)
    snprintf(val, sizeof(val), "%d hour%s, %d min%s", hours,
             hours == 1 ? "" : "s", mins, mins == 1 ? "" : "s");
  else
    snprintf(val, sizeof(val), "%d min%s", mins, mins == 1 ? "" : "s");

  add_info("Uptime", "%s", val);
}

// Count subdirectories in a path (non-recursive)
static int count_subdirs(const char *path) {
  DIR *d = opendir(path);
  if (!d)
    return 0;
  int count = 0;
  struct dirent *ent;
  while ((ent = readdir(d))) {
    if (ent->d_name[0] == '.')
      continue;
    count++;
  }
  closedir(d);
  return count;
}

// Count packages in emerge-style two-level dir (category/package)
static int count_emerge_pkgs(void) {
  DIR *d = opendir("/var/db/pkg");
  if (!d)
    return 0;
  int count = 0;
  struct dirent *cat;
  while ((cat = readdir(d))) {
    if (cat->d_name[0] == '.')
      continue;
    char path[256];
    snprintf(path, sizeof(path), "/var/db/pkg/%s", cat->d_name);
    count += count_subdirs(path);
  }
  closedir(d);
  return count;
}

// Count lines in a file (for dpkg status, apk installed)
static int count_file_lines(const char *path, const char *prefix) {
  FILE *fp = fopen(path, "r");
  if (!fp)
    return 0;
  int count = 0;
  char buf[512];
  int plen = prefix ? strlen(prefix) : 0;
  while (fgets(buf, sizeof(buf), fp)) {
    if (!prefix || strncmp(buf, prefix, plen) == 0)
      count++;
  }
  fclose(fp);
  return count;
}

static void gather_packages(void) {
  char val[128] = "";
  int n;

#ifdef __APPLE__
  // Homebrew — check both ARM and Intel Cellar paths
  const char *cellars[] = {"/opt/homebrew/Cellar", "/usr/local/Cellar", NULL};
  int total = 0;
  for (int i = 0; cellars[i]; i++) {
    DIR *d = opendir(cellars[i]);
    if (!d) continue;
    struct dirent *ent;
    while ((ent = readdir(d))) {
      if (ent->d_name[0] == '.') continue;
      total++;
    }
    closedir(d);
  }
  if (total > 0)
    snprintf(val, sizeof(val), "%d (brew)", total);
#else
  // emerge (Gentoo)
  n = count_emerge_pkgs();
  if (n > 0)
    snprintf(val, sizeof(val), "%d (emerge)", n);
  // pacman (Arch)
  if (!val[0]) {
    n = count_subdirs("/var/lib/pacman/local");
    if (n > 1) // -1 for ALPM_DB_VERSION
      snprintf(val, sizeof(val), "%d (pacman)", n - 1);
  }
  // dpkg (Debian/Ubuntu)
  if (!val[0]) {
    n = count_file_lines("/var/lib/dpkg/status", "Package:");
    if (n > 0)
      snprintf(val, sizeof(val), "%d (dpkg)", n);
  }
  // rpm (Fedora, RHEL, openSUSE, etc.)
  if (!val[0]) {
    FILE *fp = popen("rpm -qa 2>/dev/null", "r");
    if (fp) {
      n = 0;
      char buf[256];
      while (fgets(buf, sizeof(buf), fp))
        n++;
      pclose(fp);
      if (n > 0)
        snprintf(val, sizeof(val), "%d (rpm)", n);
    }
  }
  // xbps (Void)
  if (!val[0]) {
    FILE *fp = popen("xbps-query -l 2>/dev/null | wc -l", "r");
    if (fp) {
      if (fscanf(fp, "%d", &n) == 1 && n > 0)
        snprintf(val, sizeof(val), "%d (xbps)", n);
      pclose(fp);
    }
  }
  // apk (Alpine)
  if (!val[0]) {
    n = count_file_lines("/lib/apk/db/installed", "P:");
    if (n > 0)
      snprintf(val, sizeof(val), "%d (apk)", n);
  }
#endif
  
  // Nix (NixOS, or Nix package manager on other distros).
  {
    const char *home = getenv("HOME");
    char base[128] = "";
    if (home) {
      const char *b = strrchr(home, '/');
      b = b ? b + 1 : home;
      strncpy(base, b, sizeof(base) - 1);
    }

    // Only allow a username charset before it's interpolated
    // into a shell command, reject anything else rather than trying to
    // escape it.
    int base_valid = base[0] != '\0';
    for (int i = 0; base_valid && base[i]; i++) {
      char c = base[i];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
        base_valid = 0;
    }
    if (!base_valid)
      base[0] = '\0';

    char cmd[700];
    if (base[0]) {
      snprintf(cmd, sizeof(cmd),
        "sh -c '"
        "sys=$(nix-store -q --references /run/current-system/sw 2>/dev/null | wc -l); "
        "resolved=$(readlink -f /etc/profiles/per-user/%s 2>/dev/null); "
        "if [ -n \"$resolved\" ]; then "
        "  hop1=$(nix-store -q --references \"$resolved\" 2>/dev/null); "
        "  if [ -n \"$hop1\" ]; then "
        "    usr=$(nix-store -q --references \"$hop1\" 2>/dev/null | wc -l); "
        "  else "
        "    usr=$(nix-store -q --references \"$resolved\" 2>/dev/null | wc -l); "
        "  fi; "
        "else "
        "  usr=0; "
        "fi; "
        "echo \"$sys $usr\"'",
        base);
    } else {
      snprintf(cmd, sizeof(cmd),
        "sh -c '"
        "sys=$(nix-store -q --references /run/current-system/sw 2>/dev/null | wc -l); "
        "echo \"$sys 0\"'");
    }

    int nix_system = 0, nix_user = 0;
    FILE *fp = popen(cmd, "r");
    if (fp) {
      if (fscanf(fp, "%d %d", &nix_system, &nix_user) != 2) {
        nix_system = 0;
        nix_user = 0;
      }
      pclose(fp);
    }

    char nix_val[64] = "";
    if (nix_system > 0 && nix_user > 0)
      snprintf(nix_val, sizeof(nix_val), "%d (system), %d (user)", nix_system, nix_user);
    else if (nix_system > 0)
      snprintf(nix_val, sizeof(nix_val), "%d (system)", nix_system);
    else if (nix_user > 0)
      snprintf(nix_val, sizeof(nix_val), "%d (user)", nix_user);

    if (nix_val[0]) {
      if (val[0])
        snprintf(val + strlen(val), sizeof(val) - strlen(val), ", %s", nix_val);
      else
        snprintf(val, sizeof(val), "%s", nix_val);
    }
  }

  n = 0;
  FILE *flatpak_fp = popen("flatpak list --columns=ref 2>/dev/null", "r");
  if (flatpak_fp) {
    char buf[256];
    while (fgets(buf, sizeof(buf), flatpak_fp))
      n++;
    pclose(flatpak_fp);
  }
  if (n > 0) {
    char flatpak_val[32];
    snprintf(flatpak_val, sizeof(flatpak_val), "%d (flatpak)", n);
    if (val[0])
      snprintf(val + strlen(val), sizeof(val) - strlen(val), ", %s", flatpak_val);
    else
      snprintf(val, sizeof(val), "%s", flatpak_val);
  }

  if (val[0])
    add_info("Packages", "%s", val);
}

static void gather_shell(void) {
  char *shell = NULL;
  char shell_buf[64] = "";

  // Try to detect the actual running shell from parent process,
  // since $SHELL is the login shell which may differ (e.g. fish launched
  // from bash)
  {
#ifdef __APPLE__
    struct kinfo_proc kp;
    size_t klen = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getppid()};
    if (sysctl(mib, 4, &kp, &klen, NULL, 0) == 0) {
      strncpy(shell_buf, kp.kp_proc.p_comm, sizeof(shell_buf) - 1);
      shell_buf[sizeof(shell_buf) - 1] = '\0';
      if (strcmp(shell_buf, "bash") == 0 || strcmp(shell_buf, "zsh") == 0 ||
          strcmp(shell_buf, "fish") == 0 || strcmp(shell_buf, "dash") == 0 ||
          strcmp(shell_buf, "sh") == 0 || strcmp(shell_buf, "nu") == 0 ||
          strcmp(shell_buf, "elvish") == 0 || strcmp(shell_buf, "tcsh") == 0 ||
          strcmp(shell_buf, "csh") == 0 || strcmp(shell_buf, "xonsh") == 0 ||
          strcmp(shell_buf, "ksh") == 0 || strcmp(shell_buf, "ion") == 0)
        shell = shell_buf;
    }
#else
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", getppid());
    FILE *fp = fopen(path, "r");
    if (fp) {
      if (fgets(shell_buf, sizeof(shell_buf), fp)) {
        int len = strlen(shell_buf);
        while (len > 0 && (shell_buf[len - 1] == '\n' || shell_buf[len - 1] == '\r'))
          shell_buf[--len] = '\0';
        // Only use if it looks like a shell
        if (strcmp(shell_buf, "bash") == 0 || strcmp(shell_buf, "zsh") == 0 ||
            strcmp(shell_buf, "fish") == 0 || strcmp(shell_buf, "dash") == 0 ||
            strcmp(shell_buf, "sh") == 0 || strcmp(shell_buf, "nu") == 0 ||
            strcmp(shell_buf, "elvish") == 0 || strcmp(shell_buf, "tcsh") == 0 ||
            strcmp(shell_buf, "csh") == 0 || strcmp(shell_buf, "xonsh") == 0 ||
            strcmp(shell_buf, "ksh") == 0 || strcmp(shell_buf, "ion") == 0)
          shell = shell_buf;
      }
      fclose(fp);
    }
#endif
  }

  // Fall back to $SHELL (login shell)
  if (!shell)
    shell = getenv("SHELL");
  if (!shell)
    return;

  // Get just the basename
  char *name = strrchr(shell, '/');
  name = name ? name + 1 : shell;

  char version[64] = "";
  get_cmd_version(shell, version, sizeof(version));

  if (version[0])
    add_info("Shell", "%s %s", name, version);
  else
    add_info("Shell", "%s", name);
}

#ifndef __APPLE__
struct drm_modeinfo_min {
  uint32_t clock;
  uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
  uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
  uint32_t vrefresh;
  uint32_t flags;
  uint32_t type;
  char name[32];
};

struct drm_crtc_min {
  uint64_t set_connectors_ptr;
  uint32_t count_connectors;
  uint32_t crtc_id;
  uint32_t fb_id;
  uint32_t x, y;
  uint32_t gamma_size;
  uint32_t mode_valid;
  struct drm_modeinfo_min mode;
};

struct drm_encoder_min {
  uint32_t encoder_id;
  uint32_t encoder_type;
  uint32_t crtc_id;
  uint32_t possible_crtcs;
  uint32_t possible_clones;
};

struct drm_connector_min {
  uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
  uint32_t count_modes, count_props, count_encoders;
  uint32_t encoder_id, connector_id;
  uint32_t connector_type, connector_type_id;
  uint32_t connection;
  uint32_t mm_width, mm_height;
  uint32_t subpixel;
  uint32_t pad;
};

#define DRM_MIN_GETCRTC _IOWR('d', 0xA1, struct drm_crtc_min)
#define DRM_MIN_GETENCODER _IOWR('d', 0xA6, struct drm_encoder_min)
#define DRM_MIN_GETCONNECTOR _IOWR('d', 0xA7, struct drm_connector_min)

static int drm_active_mode(const char *card, uint32_t conn_id, int *w, int *h,
                           float *hz, int *mm_w, int *mm_h) {
  char dev[64];
  snprintf(dev, sizeof(dev), "/dev/dri/%s", card);
  int fd = open(dev, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return 0;

  struct drm_connector_min conn;
  memset(&conn, 0, sizeof(conn));
  conn.connector_id = conn_id;
  struct drm_modeinfo_min scratch;
  conn.modes_ptr = (uint64_t)(uintptr_t)&scratch;
  conn.count_modes = 1;
  int got = 0;
  if (ioctl(fd, DRM_MIN_GETCONNECTOR, &conn) == 0) {
    if (conn.mm_width && conn.mm_height) {
      *mm_w = (int)conn.mm_width;
      *mm_h = (int)conn.mm_height;
    }
    struct drm_encoder_min enc;
    memset(&enc, 0, sizeof(enc));
    enc.encoder_id = conn.encoder_id;
    if (conn.encoder_id && ioctl(fd, DRM_MIN_GETENCODER, &enc) == 0 &&
        enc.crtc_id) {
      struct drm_crtc_min crtc;
      memset(&crtc, 0, sizeof(crtc));
      crtc.crtc_id = enc.crtc_id;
      if (ioctl(fd, DRM_MIN_GETCRTC, &crtc) == 0 && crtc.mode_valid &&
          crtc.mode.htotal && crtc.mode.vtotal) {
        *w = crtc.mode.hdisplay;
        *h = crtc.mode.vdisplay;
        float r = crtc.mode.clock * 1000.0f /
                  ((float)crtc.mode.htotal * (float)crtc.mode.vtotal);
        if (crtc.mode.flags & 0x10)
          r *= 2.0f;
        if (crtc.mode.flags & 0x20)
          r /= 2.0f;
        if (crtc.mode.vscan > 1)
          r /= (float)crtc.mode.vscan;
        *hz = r;
        got = 1;
      }
    }
  }
  close(fd);
  return got;
}

static int read_edid(const char *conn_dir, unsigned char *edid, size_t max) {
  char path[320];
  snprintf(path, sizeof(path), "/sys/class/drm/%s/edid", conn_dir);
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return 0;
  size_t n = fread(edid, 1, max, fp);
  fclose(fp);
  if (n < 128)
    return 0;
  static const unsigned char hdr[8] = {0x00, 0xFF, 0xFF, 0xFF,
                                       0xFF, 0xFF, 0xFF, 0x00};
  return memcmp(edid, hdr, 8) == 0;
}

static void edid_name(const unsigned char *e, char *out, size_t outsz) {
  out[0] = '\0';
  for (int i = 54; i <= 108; i += 18) {
    const unsigned char *d = e + i;
    if (d[0] || d[1] || d[2] || d[3] != 0xFC)
      continue;
    size_t n = 0;
    for (int j = 5; j < 18 && n + 1 < outsz; j++) {
      if (d[j] == 0x0A)
        break;
      out[n++] = (char)d[j];
    }
    while (n > 0 && out[n - 1] == ' ')
      n--;
    out[n] = '\0';
    if (out[0])
      return;
  }
  unsigned v = ((unsigned)e[8] << 8) | e[9];
  char m[4] = {(char)('A' + ((v >> 10) & 0x1F) - 1),
               (char)('A' + ((v >> 5) & 0x1F) - 1),
               (char)('A' + (v & 0x1F) - 1), '\0'};
  for (int i = 0; i < 3; i++)
    if (m[i] < 'A' || m[i] > 'Z')
      return;
  snprintf(out, outsz, "%s%02X%02X", m, e[11], e[10]);
}

static void edid_size_mm(const unsigned char *e, int *w, int *h) {
  const unsigned char *d = e + 54;
  if (d[0] || d[1]) {
    int mw = d[12] | ((d[14] & 0xF0) << 4);
    int mh = d[13] | ((d[14] & 0x0F) << 8);
    if (mw > 0 && mh > 0) {
      *w = mw;
      *h = mh;
      return;
    }
  }
  if (e[21] && e[22]) {
    *w = e[21] * 10;
    *h = e[22] * 10;
  }
}

static float edid_refresh(const unsigned char *e) {
  const unsigned char *d = e + 54;
  unsigned clock = d[0] | ((unsigned)d[1] << 8);
  if (!clock)
    return 0;
  unsigned htotal = (d[2] | ((d[4] & 0xF0) << 4)) + (d[3] | ((d[4] & 0x0F) << 8));
  unsigned vtotal = (d[5] | ((d[7] & 0xF0) << 4)) + (d[6] | ((d[7] & 0x0F) << 8));
  if (!htotal || !vtotal)
    return 0;
  return clock * 10000.0f / (float)(htotal * vtotal);
}

static void format_hz(float hz, char *out, size_t outsz) {
  if (hz <= 0.0f) {
    out[0] = '\0';
    return;
  }
  if (fabsf(hz - roundf(hz)) < 0.05f)
    snprintf(out, outsz, "%.0f Hz", hz);
  else
    snprintf(out, outsz, "%.2f Hz", hz);
}

static int connector_is_internal(const char *conn) {
  return strncmp(conn, "eDP", 3) == 0 || strncmp(conn, "LVDS", 4) == 0 ||
         strncmp(conn, "DSI", 3) == 0;
}
#endif

static void gather_display(void) {
#ifdef __APPLE__
  FILE *fp = popen("system_profiler SPDisplaysDataType 2>/dev/null", "r");
  if (!fp) return;
  char buf[512];
  char name[64] = "", res[64] = "";
  while (fgets(buf, sizeof(buf), fp)) {
    if (!name[0]) {
      char *p = strstr(buf, "Chipset Model:");
      if (!p) p = strstr(buf, "Chip:");
      if (p) {
        p = strchr(p, ':');
        if (p) {
          p++;
          while (*p == ' ') p++;
          int len = strlen(p);
          while (len > 0 && (p[len-1]=='\n'||p[len-1]=='\r')) p[--len]='\0';
          if (len > 0 && len < (int)sizeof(name)) memcpy(name, p, len+1);
        }
      }
    }
    if (!res[0]) {
      char *p = strstr(buf, "Resolution:");
      if (p) {
        p = strchr(p, ':');
        if (p) {
          p++;
          while (*p == ' ') p++;
          int len = strlen(p);
          while (len > 0 && (p[len-1]=='\n'||p[len-1]=='\r')) p[--len]='\0';
          if (len > 0 && len < (int)sizeof(res)) memcpy(res, p, len+1);
        }
      }
    }
  }
  pclose(fp);
  if (name[0] && res[0])
    add_info("Display", "%s %s", name, res);
  else if (res[0])
    add_info("Display", "%s", res);
#else
  DIR *d = opendir("/sys/class/drm");
  if (!d)
    return;
  struct dirent *ent;
  int emitted = 0;
  while ((ent = readdir(d))) {
    // Pattern: cardN-CONNECTOR (skip bare cardN and renderD*)
    if (strncmp(ent->d_name, "card", 4) != 0)
      continue;
    const char *dash = strchr(ent->d_name + 4, '-');
    if (!dash)
      continue;

    char path[320];
    snprintf(path, sizeof(path), "/sys/class/drm/%s/status", ent->d_name);
    FILE *fp = fopen(path, "r");
    if (!fp)
      continue;
    char status[32] = "";
    if (fgets(status, sizeof(status), fp)) {
      int l = strlen(status);
      while (l > 0 && (status[l - 1] == '\n' || status[l - 1] == '\r'))
        status[--l] = '\0';
    }
    fclose(fp);
    if (strcmp(status, "connected") != 0)
      continue;

    snprintf(path, sizeof(path), "/sys/class/drm/%s/modes", ent->d_name);
    fp = fopen(path, "r");
    if (!fp)
      continue;
    char mode[32] = "";
    if (fgets(mode, sizeof(mode), fp)) {
      int l = strlen(mode);
      while (l > 0 && (mode[l - 1] == '\n' || mode[l - 1] == '\r'))
        mode[--l] = '\0';
    }
    fclose(fp);
    if (!mode[0])
      continue;

    const char *conn = dash + 1;
    char card[32];
    size_t card_len = (size_t)(dash - ent->d_name);
    if (card_len >= sizeof(card))
      continue;
    memcpy(card, ent->d_name, card_len);
    card[card_len] = '\0';

    unsigned char edid[256];
    int have_edid = read_edid(ent->d_name, edid, sizeof(edid));

    int w = 0, h = 0, mm_w = 0, mm_h = 0;
    float hz = 0.0f;
    unsigned conn_id = 0;
    snprintf(path, sizeof(path), "/sys/class/drm/%s/connector_id",
             ent->d_name);
    fp = fopen(path, "r");
    if (fp) {
      if (fscanf(fp, "%u", &conn_id) != 1)
        conn_id = 0;
      fclose(fp);
    }
    if (conn_id)
      drm_active_mode(card, conn_id, &w, &h, &hz, &mm_w, &mm_h);

    if (hz <= 0.0f && have_edid)
      hz = edid_refresh(edid);
    if ((!mm_w || !mm_h) && have_edid)
      edid_size_mm(edid, &mm_w, &mm_h);

    char res[32];
    if (w > 0 && h > 0)
      snprintf(res, sizeof(res), "%dx%d", w, h);
    else
      snprintf(res, sizeof(res), "%s", mode);

    char label[80];
    char name[32] = "";
    if (have_edid)
      edid_name(edid, name, sizeof(name));
    snprintf(label, sizeof(label), "Display (%s)", name[0] ? name : conn);

    char inches[16] = "";
    if (mm_w > 0 && mm_h > 0) {
      int diag = (int)lroundf(
          sqrtf((float)(mm_w * mm_w + mm_h * mm_h)) / 25.4f);
      if (diag > 0)
        snprintf(inches, sizeof(inches), " in %d\"", diag);
    }
    char rate[32];
    format_hz(hz, rate, sizeof(rate));
    const char *sep = rate[0] ? (inches[0] ? ", " : " @ ") : "";

    add_info(label, "%s%s%s%s [%s]", res, inches, sep, rate,
             connector_is_internal(conn) ? "Built-in" : "External");
    emitted++;
  }
  closedir(d);

  // Fallback: read first mode from any card
  if (!emitted) {
    d = opendir("/sys/class/drm");
    if (!d) return;
    while ((ent = readdir(d))) {
      if (strncmp(ent->d_name, "card", 4) != 0)
        continue;
      char path[320];
      snprintf(path, sizeof(path), "/sys/class/drm/%s/modes", ent->d_name);
      FILE *fp = fopen(path, "r");
      if (!fp)
        continue;
      char mode[32] = "";
      if (fgets(mode, sizeof(mode), fp)) {
        int l = strlen(mode);
        while (l > 0 && (mode[l - 1] == '\n' || mode[l - 1] == '\r'))
          mode[--l] = '\0';
      }
      fclose(fp);
      if (mode[0]) {
        add_info("Display", "%s", mode);
        break;
      }
    }
    closedir(d);
  }
#endif
}

static void gather_wm(void) {
#ifdef __APPLE__
  add_info("WM", "Aqua");
#else
  // Check WAYLAND_DISPLAY or XDG_SESSION_TYPE to determine session type
  char *wayland = getenv("WAYLAND_DISPLAY");
  char *session = getenv("XDG_SESSION_TYPE");
  char *desktop = getenv("XDG_CURRENT_DESKTOP");
  int is_wayland =
      (wayland && wayland[0]) || (session && strcmp(session, "wayland") == 0);

  // Try to figure out the WM name. Process detection is most accurate
  // (e.g. dwl sets XDG_CURRENT_DESKTOP=sway for compat), so try that first.
  char wm[64] = "";
  int wm_is_binary = 0; // true only if wm[] holds an actual invocable binary name

  // 1. Check env vars for specific WMs
  char *hyprland = getenv("HYPRLAND_INSTANCE_SIGNATURE");
  if (hyprland) {
    strcpy(wm, "Hyprland");
    wm_is_binary = 1;
  }

  // 2. Try process list by scanning /proc/*/comm
  if (!wm[0]) {
    static const char *known_wms[] = {"dwl",   "sway",    "river", "labwc",
                                      "weston", "i3",      "bspwm", "openbox",
                                      "awesome", "dwm",    NULL};
    DIR *proc = opendir("/proc");
    if (proc) {
      struct dirent *ent;
      while ((ent = readdir(proc)) && !wm[0]) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9')
          continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", ent->d_name);
        FILE *fp = fopen(path, "r");
        if (!fp)
          continue;
        char comm[64] = "";
        if (fgets(comm, sizeof(comm), fp)) {
          int len = strlen(comm);
          while (len > 0 && (comm[len - 1] == '\n' || comm[len - 1] == '\r'))
            comm[--len] = '\0';
          for (int i = 0; known_wms[i]; i++) {
            if (strcmp(comm, known_wms[i]) == 0) {
              strncpy(wm, comm, sizeof(wm) - 1);
              wm_is_binary = 1;
              break;
            }
          }
        }
        fclose(fp);
      }
      closedir(proc);
    }
  }

  // 3. Fall back to DE-to-WM mapping from XDG_CURRENT_DESKTOP
  if (!wm[0] && desktop && desktop[0]) {
    char first[32];
    int n = 0;
    while (desktop[n] && desktop[n] != ':' && n < (int)sizeof(first) - 1) {
      first[n] = desktop[n];
      n++;
    }
    first[n] = '\0';
    if (strcasecmp(first, "KDE") == 0)
      strncpy(wm, "KWin", sizeof(wm) - 1);
    else if (strcasecmp(first, "GNOME") == 0)
      strncpy(wm, "Mutter", sizeof(wm) - 1);
    else if (strcasecmp(first, "XFCE") == 0)
      strncpy(wm, "xfwm4", sizeof(wm) - 1);
    else if (strcasecmp(first, "Cinnamon") == 0)
      strncpy(wm, "Muffin", sizeof(wm) - 1);
    else if (strcasecmp(first, "MATE") == 0)
      strncpy(wm, "Marco", sizeof(wm) - 1);
    else if (strcasecmp(first, "LXQt") == 0)
      strncpy(wm, "Openbox", sizeof(wm) - 1);
    else if (strcasecmp(first, "Budgie") == 0)
      strncpy(wm, "Mutter", sizeof(wm) - 1);
    else if (strcasecmp(first, "Deepin") == 0)
      strncpy(wm, "KWin", sizeof(wm) - 1);
    else {
      // Not a known DE name — likely the WM's own name (e.g. niri),
      // which is also a real invocable binary.
      strncpy(wm, desktop, sizeof(wm) - 1);
      wm_is_binary = 1;
    }
  }

  if (wm[0]) {
    char version[64] = "";
    if (wm_is_binary)
      get_cmd_version(wm, version, sizeof(version));
    if (version[0])
      add_info("WM", "%s %s%s", wm, version, is_wayland ? " (Wayland)" : "");
    else
      add_info("WM", "%s%s", wm, is_wayland ? " (Wayland)" : "");
  }
#endif
}

static void gather_displaymanager(void) {
#ifndef __APPLE__
  static const char *known_dms[] = {"sddm",    "gdm",   "gdm3", "lightdm",
                                    "lxdm",    "greetd", "xdm",  "slim",
                                    "lemurs",  "ly",    NULL};
  static const struct {
    const char *id;
    const char *label;
  } labels[] = {
      {"sddm", "SDDM"},       {"gdm", "GDM"},         {"gdm3", "GDM"},
      {"lightdm", "LightDM"}, {"lxdm", "LXDM"},       {"greetd", "greetd"},
      {"xdm", "XDM"},         {"slim", "SLiM"},       {"lemurs", "lemurs"},
      {"ly", "ly"},           {NULL, NULL},
  };
  const char *matched_id = NULL;

  // Scan running processes, portable across init systems (works on
  // Gentoo/OpenRC, runit, s6, etc.), and reflects what's running
  // right now rather than what's just enabled.
  DIR *proc = opendir("/proc");
  if (proc) {
    struct dirent *ent;
    while ((ent = readdir(proc)) && !matched_id) {
      if (ent->d_name[0] < '1' || ent->d_name[0] > '9')
        continue;
      char path[64];
      snprintf(path, sizeof(path), "/proc/%s/comm", ent->d_name);
      FILE *fp = fopen(path, "r");
      if (!fp)
        continue;
      char comm[64] = "";
      if (fgets(comm, sizeof(comm), fp)) {
        int len = strlen(comm);
        while (len > 0 && (comm[len - 1] == '\n' || comm[len - 1] == '\r'))
          comm[--len] = '\0';
        for (int i = 0; known_dms[i]; i++) {
          if (strcmp(comm, known_dms[i]) == 0) {
            matched_id = known_dms[i];
            break;
          }
        }
      }
      fclose(fp);
    }
    closedir(proc);
  }

  if (matched_id) {
    for (int i = 0; labels[i].id; i++) {
      if (strcmp(labels[i].id, matched_id) == 0) {
        add_info("Display Manager", "%s", labels[i].label);
        break;
      }
    }
  }
#endif
}

static void gather_cpu(void) {
#ifdef __APPLE__
  char name[128] = "";
  if (sysctl_str("machdep.cpu.brand_string", name, sizeof(name))) {
    int cores = sysctl_int("hw.ncpu");
    long freq_hz = sysctl_long("hw.cpufrequency_max");
    if (freq_hz > 0) {
      float ghz = freq_hz / 1e9f;
      add_info("CPU", "%s (%d) @ %.2f GHz", name, cores, ghz);
    } else if (cores > 0) {
      add_info("CPU", "%s (%d)", name, cores);
    } else {
      add_info("CPU", "%s", name);
    }
  }
#else
  char name[128] = "";
  int cores = 0;
  float max_ghz = 0;

  // Try x86 model name first
  FILE *fp = fopen("/proc/cpuinfo", "r");
  if (fp) {
    char buf[256];
    while (fgets(buf, sizeof(buf), fp)) {
      if (!name[0] && strncmp(buf, "model name", 10) == 0) {
        char *val = strchr(buf, ':');
        if (val) {
          val++;
          while (*val == ' ')
            val++;
          int len = strlen(val);
          while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r'))
            len--;
          if (len > 0 && len < (int)sizeof(name)) {
            memcpy(name, val, len);
            name[len] = '\0';
            char *at = strstr(name, " @ ");
            if (at)
              *at = '\0';
          }
        }
      }
      if (strncmp(buf, "processor", 9) == 0)
        cores++;
    }
    fclose(fp);
  }

  // ARM/Apple Silicon: extract chip from device-tree model
  if (!name[0]) {
    char model[128] = "";
    fp = fopen("/proc/device-tree/model", "r");
    if (fp) {
      if (fgets(model, sizeof(model), fp)) {
        int len = strlen(model);
        while (len > 0 && (model[len - 1] == '\n' || model[len - 1] == '\0'))
          len--;
        model[len] = '\0';
      }
      fclose(fp);
    }
    // Extract chip name like "M1" from "Apple MacBook Air (M1, 2020)"
    char *paren = strchr(model, '(');
    if (paren) {
      paren++;
      char *comma = strchr(paren, ',');
      char *end = comma ? comma : strchr(paren, ')');
      if (end) {
        snprintf(name, sizeof(name), "Apple %.*s", (int)(end - paren), paren);
      }
    }
  }

  // Get max frequency from cpufreq
  {
    DIR *cpufreq = opendir("/sys/devices/system/cpu/cpufreq");
    if (cpufreq) {
      struct dirent *ent;
      long max_khz = 0;
      while ((ent = readdir(cpufreq))) {
        if (strncmp(ent->d_name, "policy", 6) != 0)
          continue;
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpufreq/%s/cpuinfo_max_freq",
                 ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
          continue;
        long khz = 0;
        if (fscanf(f, "%ld", &khz) == 1 && khz > max_khz)
          max_khz = khz;
        fclose(f);
      }
      closedir(cpufreq);
      if (max_khz > 0)
        max_ghz = max_khz / 1000000.0f;
    }
  }

  if (name[0]) {
    if (cores > 0 && max_ghz > 0)
      add_info("CPU", "%s (%d) @ %.2f GHz", name, cores, max_ghz);
    else if (cores > 0)
      add_info("CPU", "%s (%d)", name, cores);
    else
      add_info("CPU", "%s", name);
  }
#endif
}

// Extract the human product name from `lspci -d VVVV:DDDD` output.
// Example input: "01:00.0 VGA compatible controller: NVIDIA Corporation
// AD106M [GeForce RTX 4070 Max-Q / Mobile] (rev a1)"
// We prefer the bracket content; otherwise the chunk after "Corporation ".
#ifndef __APPLE__
// Read pci.ids instead of running lspci: lspci reads config space, which
// wakes a runtime-suspended dGPU and can stall startup for ~2s.
static int pci_ids_lookup(FILE *fp, unsigned ven, unsigned dev, char *line,
                          int linelen) {
  char buf[512], vname[256] = "";
  int in_vendor = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    if (buf[0] == '#' || buf[0] == '\n')
      continue;
    buf[strcspn(buf, "\r\n")] = '\0';
    unsigned id;
    if (buf[0] != '\t') {
      if (in_vendor || (buf[0] == 'C' && buf[1] == ' '))
        return 0;
      if (sscanf(buf, "%x", &id) == 1 && id == ven && strlen(buf) > 6) {
        in_vendor = 1;
        snprintf(vname, sizeof(vname), "%s", buf + 6);
      }
    } else if (in_vendor && buf[1] != '\t' && strlen(buf) > 7 &&
               sscanf(buf + 1, "%x", &id) == 1 && id == dev) {
      snprintf(line, linelen, "00:00.0 VGA compatible controller: %s %s",
               vname, buf + 7);
      return 1;
    }
  }
  return 0;
}

static int gpu_lookup_pci_ids(const char *pci_id, char *line, int linelen) {
  static const char *paths[] = {"/usr/share/hwdata/pci.ids",
                                "/usr/share/misc/pci.ids",
                                "/usr/share/pci.ids"};
  unsigned ven, dev;
  if (sscanf(pci_id, "%x:%x", &ven, &dev) != 2)
    return 0;
  for (int i = 0; i < 3; i++) {
    FILE *fp = fopen(paths[i], "r");
    if (!fp)
      continue;
    int ok = pci_ids_lookup(fp, ven, dev, line, linelen);
    fclose(fp);
    return ok;
  }
  return 0;
}

static int gpu_lookup_lspci(const char *pci_id, char *out, int outlen) {
  if (!pci_id || !pci_id[0])
    return 0;
  char line[512];
  int ok = 0;
  FILE *fp = NULL;
  int have = gpu_lookup_pci_ids(pci_id, line, sizeof(line));
  if (!have) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "lspci -d %s 2>/dev/null", pci_id);
    fp = popen(cmd, "r");
    if (!fp)
      return 0;
    have = fgets(line, sizeof(line), fp) != NULL;
  }
  if (have) {
    int l = strlen(line);
    while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r'))
      line[--l] = '\0';
    char *rev = strstr(line, " (rev ");
    if (rev)
      *rev = '\0';

    char *lb = strrchr(line, '[');
    char *rb = strrchr(line, ']');
    const char *name = NULL;

    // AMD's lspci strings always wrap the vendor tag in brackets
    // (e.g. "[AMD/ATI]"); discrete cards additionally wrap the product
    // name in a second pair ("[Radeon RX 9070 XT]"), but some iGPUs only
    // have the single vendor bracket. Blindly taking the last bracket
    // pair picks up "AMD/ATI" in that case, so count brackets first.
    int bracket_count = 0;
    for (char *pp = line; *pp; pp++)
      if (*pp == '[')
        bracket_count++;

    if (bracket_count >= 2 && lb && rb && rb > lb) {
      *rb = '\0';
      name = lb + 1;
    } else if (lb && rb && rb > lb) {
      char *after = rb + 1;
      while (*after == ' ')
        after++;
      if (*after)
        name = after;
    }

    if (!name) {
      char *corp = strstr(line, " Corporation ");
      int skip = corp ? 13 : 0;
      if (!corp) {
        corp = strstr(line, " Corp ");
        if (corp)
          skip = 6;
      }
      // Skip past "bus:dev.fn class:" prefix even if no Corporation.
      if (!corp) {
        char *c1 = strchr(line, ':');
        if (c1) {
          char *c2 = strchr(c1 + 1, ':');
          if (c2) {
            corp = c2;
            skip = 1;
          }
        }
      }
      name = corp ? (corp + skip) : line;
      while (*name == ' ')
        name++;
    }

    if (name && *name) {
      strncpy(out, name, outlen - 1);
      out[outlen - 1] = '\0';
      ok = 1;
    }
  }
  if (fp)
    pclose(fp);
  return ok;
}

static int str_ci_contains(const char *haystack, const char *needle) {
  size_t hlen = strlen(haystack), nlen = strlen(needle);
  if (nlen == 0 || nlen > hlen)
    return 0;
  for (size_t i = 0; i + nlen <= hlen; i++) {
    size_t j = 0;
    while (j < nlen &&
           tolower((unsigned char)haystack[i + j]) ==
               tolower((unsigned char)needle[j]))
      j++;
    if (j == nlen)
      return 1;
  }
  return 0;
}

// Better to show no [Integrated]/[Discrete] tag than a wrong one.
enum gpu_kind { GPU_UNKNOWN = -1, GPU_DISCRETE = 0, GPU_INTEGRATED = 1 };

// Last resort for AMD, when the driver can't be asked: go by the name alone.
static int amd_name_gpu_kind(const char *name) {
  static const char *codenames[] = {
      "Raphael",     "Phoenix",     "Phoenix2",  "Hawk Point",
      "Renoir",      "Cezanne",     "Rembrandt", "Picasso",
      "Raven",       "Raven2",      "Van Gogh",  "Mendocino",
      "Barcelo",     "Strix Point", "Strix Halo", "Krackan Point",
      NULL};
  for (int i = 0; codenames[i]; i++)
    if (str_ci_contains(name, codenames[i]))
      return GPU_INTEGRATED;

  if (str_ci_contains(name, "RX ") || str_ci_contains(name, "Pro ") ||
      str_ci_contains(name, "Instinct"))
    return GPU_DISCRETE;
  // "Radeon Graphics" is what AMD calls its integrated GPUs. 
  if (str_ci_contains(name, "Radeon Graphics"))
    return GPU_INTEGRATED;
  const char *r = strstr(name, "Radeon ");
  if (r) {
    r += 7;
    int digits = 0;
    while (r[digits] >= '0' && r[digits] <= '9')
      digits++;
    char suffix = r[digits];
    char after = suffix ? r[digits + 1] : '\0';
    if (digits >= 3 && (suffix == 'M' || suffix == 'S') &&
        (after == '\0' || after == ' ' || after == '/'))
      return GPU_INTEGRATED;
  }
  return GPU_UNKNOWN;
}

// Minimal copy of struct drm_amdgpu_info from amdgpu_drm.h, enough to ask
// the kernel for AMDGPU_INFO_DEV_INFO without depending on libdrm.
struct amdgpu_info_min {
  uint64_t return_pointer;
  uint32_t return_size;
  uint32_t query;
  uint32_t request_union[4]; // unused for DEV_INFO
};
#define AMDGPU_MIN_INFO _IOW('d', 0x40 + 0x05, struct amdgpu_info_min)
#define AMDGPU_MIN_INFO_DEV_INFO 0x16
#define AMDGPU_MIN_IDS_FLAGS_OFFSET 136 // offsetof(drm_amdgpu_info_device, ids_flags)
#define AMDGPU_MIN_IDS_FLAGS_FUSION 0x1 // set on APUs

// AMDGPU_INFO is DRM_AUTH, which a second opener of the card node fails
// unless it's master. The render node is always allowed, so find that.
static int find_render_node(const char *card, char *out, size_t outsz) {
  char path[320];
  snprintf(path, sizeof(path), "/sys/class/drm/%s/device/drm", card);
  DIR *d = opendir(path);
  if (!d)
    return 0;
  struct dirent *e;
  int found = 0;
  while ((e = readdir(d))) {
    if (strncmp(e->d_name, "renderD", 7) == 0) {
      snprintf(out, outsz, "/dev/dri/%s", e->d_name);
      found = 1;
      break;
    }
  }
  closedir(d);
  return found;
}

// Returns 1 if the GPU is an APU (integrated), 0 if discrete, -1 if the
// driver couldn't be asked. want_device_id (from PCI_ID, 0 = skip) is
// checked against what the kernel reports, so a layout mismatch falls back
// to the name heuristic instead of returning garbage.
static int amdgpu_is_apu(const char *card, unsigned want_device_id) {
  char node[300];
  if (!find_render_node(card, node, sizeof(node)))
    return -1;
  int fd = open(node, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    return -1;

  unsigned char info[512];
  memset(info, 0, sizeof(info));
  struct amdgpu_info_min req;
  memset(&req, 0, sizeof(req));
  req.return_pointer = (uint64_t)(uintptr_t)info;
  req.return_size = sizeof(info);
  req.query = AMDGPU_MIN_INFO_DEV_INFO;
  int ret = ioctl(fd, AMDGPU_MIN_INFO, &req);
  close(fd);
  if (ret != 0)
    return -1;

  uint32_t device_id;
  memcpy(&device_id, info, sizeof(device_id));
  if (want_device_id && device_id != want_device_id)
    return -1;

  uint64_t flags;
  memcpy(&flags, info + AMDGPU_MIN_IDS_FLAGS_OFFSET, sizeof(flags));
  return (flags & AMDGPU_MIN_IDS_FLAGS_FUSION) ? 1 : 0;
}

// The [Integrated]/[Discrete] tag for a GPU, or "" when there is no good
// basis for one. amd_apu is amdgpu_is_apu()'s answer: 1 or 0 if the driver
// said, -1 if it couldn't be asked, in which case the AMD name decides.
static const char *classify_gpu(const char *driver, const char *name, int amd_apu) {
  int kind = GPU_UNKNOWN;
  if (!strcmp(driver, "i915") || !strcmp(driver, "xe"))
    kind = GPU_INTEGRATED; 
  else if (!strcmp(driver, "nvidia") || !strcmp(driver, "nouveau"))
    kind = GPU_DISCRETE;
  else if (!strcmp(driver, "amdgpu"))
    kind = amd_apu >= 0 ? (amd_apu ? GPU_INTEGRATED : GPU_DISCRETE)
                        : amd_name_gpu_kind(name);
  return kind == GPU_INTEGRATED ? "Integrated"
         : kind == GPU_DISCRETE ? "Discrete"
                                : "";
}
#endif

// --- GPU table ---
// Cards are collected into a table before anything is printed, because no
// single source sees them all. On Linux, NVIDIA's compute-only boards
// (nvidia_drm unloaded, no monitor attached) have no cardN node at all and
// only show up through nvidia-smi; the table lets those boards merge with —
// or stand beside — whatever DRM found. On macOS a single
// system_profiler run carries every card.

#define MAX_GPUS 8

struct gpu_info {
  char name[160];
  char type[16];
  char bus[24];     // PCI slot, domains left as the source spells them
  char dev_dir[64]; // sysfs device dir, so usage can be re-read on refresh
  // Sizes in MiB, 0 when the source does not report that pool. GTT is the
  // aperture onto system RAM - on an APU that is what gets allocated from.
  unsigned long long vram, vram_used, gtt, gtt_used;
  enum { GPU_STATIC, GPU_SYSFS, GPU_NVIDIA } usage_source;
  int have_vram_used, have_gtt_used;
};


static struct gpu_info gpus[MAX_GPUS];
static int gpu_count;

static int gpu_add(const char *name, const char *type, const char *bus) {
  if (gpu_count >= MAX_GPUS)
    return -1;
  struct gpu_info *g = &gpus[gpu_count];
  memset(g, 0, sizeof(*g));
  snprintf(g->name, sizeof(g->name), "%s", name);
  snprintf(g->type, sizeof(g->type), "%s", type ? type : "");
  snprintf(g->bus, sizeof(g->bus), "%s", bus ? bus : "");
  return gpu_count++;
}

static char *strip_ws(char *s) {
  while (*s == ' ' || *s == '\t')
    s++;
  size_t l = strlen(s);
  while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ' ||
                   s[l - 1] == '\t'))
    s[--l] = '\0';
  return s;
}

static void format_mib(unsigned long long mib, char *out, size_t outsz) {
  if (mib >= 1024)
    snprintf(out, outsz, "%.1f GiB", mib / 1024.0);
  else
    snprintf(out, outsz, "%llu MiB", mib);
}

// What goes inside the parentheses: used/total per pool once a usage figure
// is known, bare totals otherwise. Both pools get labelled, one pool not.
static void gpu_cap(const struct gpu_info *g, char *out, size_t outsz) {
  char vram[64] = "", gtt[64] = "";
  const struct {
    unsigned long long total, used;
    int have_used;
    char *dst;
    size_t dstsz;
  } pools[] = {{g->vram, g->vram_used, g->have_vram_used, vram, sizeof(vram)},
               {g->gtt, g->gtt_used, g->have_gtt_used, gtt, sizeof(gtt)}};

  for (int p = 0; p < 2; p++) {
    if (!pools[p].total)
      continue;
    char total[24];
    format_mib(pools[p].total, total, sizeof(total));
    if (pools[p].have_used) {
      char used[24];
      format_mib(pools[p].used, used, sizeof(used));
      snprintf(pools[p].dst, pools[p].dstsz, "%s/%s", used, total);
    } else {
      snprintf(pools[p].dst, pools[p].dstsz, "%s", total);
    }
  }

  if (vram[0] && gtt[0])
    snprintf(out, outsz, "VRAM %s, GTT %s", vram, gtt);
  else if (vram[0])
    snprintf(out, outsz, "%s", vram);
  else if (gtt[0])
    snprintf(out, outsz, "GTT %s", gtt);
  else
    out[0] = '\0';
}

// Print one GPU row: appended on the initial pass, rewritten in place on a
// refresh tick (the rows are consecutive, so the offset from the field's
// first row identifies this one).
static void gpu_report(int i) {
  const struct gpu_info *g = &gpus[i];
  char cap[160], msg[MAX_LINE_LEN];
  gpu_cap(g, cap, sizeof(cap));

  if (cap[0] && g->type[0])
    snprintf(msg, sizeof(msg), "%s [%s] (%s)", g->name, g->type, cap);
  else if (cap[0])
    snprintf(msg, sizeof(msg), "%s (%s)", g->name, cap);
  else if (g->type[0])
    snprintf(msg, sizeof(msg), "%s [%s]", g->name, g->type);
  else
    snprintf(msg, sizeof(msg), "%s", g->name);

  refresh_offset = i;
  add_info("GPU", "%s", msg);
  refresh_offset = 0;
}

#ifndef __APPLE__
// nvidia-smi pads the PCI domain to eight digits, sysfs to four.
static const char *busid_normalized(const char *bus) {
  while (bus[0] == '0' && isxdigit((unsigned char)bus[1]))
    bus++;
  return bus;
}

// PCI bus ids are hex, but sysfs and nvidia-smi don't agree on case.
static int str_ieq(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return 0;
    a++;
    b++;
  }
  return *a == *b;
}

static struct gpu_info *gpu_find(const char *bus) {
  bus = busid_normalized(bus);
  if (!bus[0])
    return NULL;
  for (int i = 0; i < gpu_count; i++)
    if (gpus[i].bus[0] && str_ieq(busid_normalized(gpus[i].bus), bus))
      return &gpus[i];
  return NULL;
}

static int gpu_parse_size(char *text, unsigned long long *out) {
  char *start = strip_ws(text), *end;
  if (!isdigit((unsigned char)*start))
    return 0;
  errno = 0;
  unsigned long long value = strtoull(start, &end, 10);
  if (errno || *end)
    return 0;
  *out = value;
  return 1;
}

static int gpu_read_mib(const char *dir, const char *file, unsigned long long *out) {
  char path[256], buf[64];
  snprintf(path, sizeof(path), "%s/%s", dir, file);
  FILE *fp = fopen(path, "r");
  if (!fp)
    return 0;
  unsigned long long bytes;
  int ok = fgets(buf, sizeof(buf), fp) && gpu_parse_size(buf, &bytes);
  fclose(fp);
  if (ok)
    *out = bytes / 1048576;
  return ok;
}

// Keep the last successful sample when a counter is unavailable.
static void gpu_used_sysfs(struct gpu_info *g) {
  if (g->usage_source != GPU_SYSFS)
    return;
  if (g->vram && gpu_read_mib(g->dev_dir, "mem_info_vram_used", &g->vram_used))
    g->have_vram_used = 1;
  if (g->gtt && gpu_read_mib(g->dev_dir, "mem_info_gtt_used", &g->gtt_used))
    g->have_gtt_used = 1;
}

// amdgpu/radeon expose their memory through sysfs. VRAM is the card's own
// memory — on an APU just the carve-out — while GTT is the aperture onto
// system RAM, which is where an APU actually allocates from.
static void gpu_mem_sysfs(struct gpu_info *g, const char *dev_dir) {
  gpu_read_mib(dev_dir, "mem_info_vram_total", &g->vram);
  gpu_read_mib(dev_dir, "mem_info_gtt_total", &g->gtt);
  if (!g->vram && !g->gtt)
    return;
  snprintf(g->dev_dir, sizeof(g->dev_dir), "%s", dev_dir);
  g->usage_source = GPU_SYSFS;
  gpu_used_sysfs(g);
}

// nvidia-smi is a subprocess, so its rows are refreshed every Nth tick
// instead of every second.
#define GPU_NVIDIA_TICKS 5
static int gpu_has_nvidia;
static int gpu_nvidia_tick;

// Everything NVIDIA, whether or not a DRM node exists for it.
static void gpu_nvidia(void) {
  FILE *fp = popen(
      "nvidia-smi --query-gpu=pci.bus_id,name,memory.total,memory.used "
      "--format=csv,noheader,nounits 2>/dev/null",
      "r");
  if (!fp)
    return;
  char line[256];
  while (fgets(line, sizeof(line), fp)) {
    // The CSV is not quoted, so a comma in the name would shift the fields.
    // Bus id never has one and the last two fields are numbers, so split
    // off the first field from the left and the two numbers from the right;
    // whatever is left in between is the name.
    char *comma = strchr(line, ',');
    if (!comma)
      continue;
    *comma++ = '\0';
    char *name = comma;
    comma = strrchr(name, ',');
    if (!comma)
      continue;
    *comma++ = '\0';
    char *used = comma;
    comma = strrchr(name, ',');
    if (!comma)
      continue;
    *comma++ = '\0';
    unsigned long long total;
    if (!gpu_parse_size(comma, &total))
      continue;
    name = strip_ws(name);
    const char *bus = strip_ws(line);
    if (!name[0] || !total)
      continue; // malformed line
    struct gpu_info *g = gpu_find(bus);
    if (!g) {
      // A board appearing mid-animation is not worth reflowing the output.
      if (is_refresh_pass)
        continue;
      if (gpu_add(name, "Discrete", bus) < 0)
        continue;
      g = &gpus[gpu_count - 1];
    } else if (strcmp(g->name, "NVIDIA GPU") == 0) {
      // DRM found the board but lspci could not name it; take nvidia-smi's.
      snprintf(g->name, sizeof(g->name), "%s", name);
    }
    g->vram = total;
    g->usage_source = GPU_NVIDIA;
    if (gpu_parse_size(used, &g->vram_used))
      g->have_vram_used = 1;
    gpu_has_nvidia = 1;
  }
  pclose(fp);
}

// Refresh tick: re-read what changes, leave names, totals and rows alone.
static void gpu_refresh(void) {
  int redraw = 0;
  for (int i = 0; i < gpu_count; i++)
    if (gpus[i].usage_source == GPU_SYSFS) {
      gpu_used_sysfs(&gpus[i]);
      redraw = 1;
    }
  gpu_nvidia_tick = (gpu_nvidia_tick + 1) % GPU_NVIDIA_TICKS;
  if (gpu_has_nvidia && gpu_nvidia_tick == 0) {
    gpu_nvidia();
    redraw = 1;
  }
  if (redraw)
    for (int i = 0; i < gpu_count; i++)
      gpu_report(i);
}
#endif

#ifdef __APPLE__
// system_profiler prints "VRAM (Total): 1536 MB" on cards that have their own
// memory; Apple Silicon GPUs have none and omit the key entirely.
static unsigned long long gpu_vram_profiler(const char *val) {
  unsigned long long n = strtoull(val, NULL, 10);
  if (!n)
    return 0;
  unsigned long long mib = 0;
  for (const char *p = val; *p; p++) {
    char c = (char)tolower((unsigned char)*p);
    if (c == 't')
      mib = n * 1024 * 1024;
    else if (c == 'g')
      mib = n * 1024;
    else if (c == 'm')
      mib = n;
    else if (c == 'k')
      mib = n / 1024;
  }
  return mib;
}
#endif

static void gather_gpu(void) {
#ifdef __APPLE__
  // No usage figures to poll, and re-running system_profiler every second
  // would cost more than the animation itself.
  if (is_refresh_pass)
    return;
  gpu_count = 0;
  FILE *fp = popen("system_profiler SPDisplaysDataType 2>/dev/null", "r");
  if (!fp)
    return;
  char buf[512];
  while (fgets(buf, sizeof(buf), fp)) {
    char *p = strstr(buf, "Chipset Model:");
    const char *key = "Chipset Model:";
    if (!p) {
      p = strstr(buf, "Chip:");
      key = "Chip:";
    }
    if (p) {
      char *v = strip_ws(p + strlen(key));
      if (*v)
        gpu_add(v, "", "");
      continue;
    }
    p = strstr(buf, "VRAM (Total):");
    if (p && gpu_count > 0)
      gpus[gpu_count - 1].vram =
          gpu_vram_profiler(strip_ws(p + strlen("VRAM (Total):")));
  }
  pclose(fp);
#else
  if (is_refresh_pass) {
    gpu_refresh();
    return;
  }
  gpu_count = 0;
  gpu_has_nvidia = 0;
  DIR *d = opendir("/sys/class/drm");
  struct dirent *ent;
  // No /sys/class/drm at all is fine — NVIDIA-only boxes still get listed.
  while (d && (ent = readdir(d))) {
    // Only cardN (not cardN-CONNECTOR or renderD*)
    if (strncmp(ent->d_name, "card", 4) != 0)
      continue;
    int all_digits = 1;
    for (int i = 4; ent->d_name[i]; i++) {
      if (ent->d_name[i] < '0' || ent->d_name[i] > '9') {
        all_digits = 0;
        break;
      }
    }
    if (!all_digits)
      continue;

    char path[256];
    snprintf(path, sizeof(path), "/sys/class/drm/%s/device/uevent",
             ent->d_name);
    FILE *fp = fopen(path, "r");
    if (!fp)
      continue;
    char driver[32] = "", pci_id[16] = "", compat[64] = "", slot[32] = "";
    char buf[256];
    while (fgets(buf, sizeof(buf), fp)) {
      if (strncmp(buf, "DRIVER=", 7) == 0) {
        char *v = buf + 7;
        int l = strlen(v);
        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r'))
          v[--l] = '\0';
        strncpy(driver, v, sizeof(driver) - 1);
      } else if (strncmp(buf, "PCI_SLOT_NAME=", 14) == 0) {
        char *v = buf + 14;
        int l = strlen(v);
        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r'))
          v[--l] = '\0';
        strncpy(slot, v, sizeof(slot) - 1);
      } else if (strncmp(buf, "PCI_ID=", 7) == 0) {
        char *v = buf + 7;
        int l = strlen(v);
        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r'))
          v[--l] = '\0';
        strncpy(pci_id, v, sizeof(pci_id) - 1);
      } else if (strncmp(buf, "OF_COMPATIBLE_0=", 16) == 0) {
        char *v = buf + 16;
        int l = strlen(v);
        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r'))
          v[--l] = '\0';
        strncpy(compat, v, sizeof(compat) - 1);
      }
    }
    fclose(fp);

    char name[160] = "";
    const char *type = "";

    // Skip display subsystems — they're not GPUs
    if (strstr(compat, "display-subsystem"))
      continue;

    if (strncmp(compat, "apple,agx", 9) == 0) {
      char cpu[64] = "";
      FILE *mfp = fopen("/proc/device-tree/model", "r");
      if (mfp) {
        char model[128];
        if (fgets(model, sizeof(model), mfp)) {
          char *paren = strchr(model, '(');
          if (paren) {
            paren++;
            char *comma = strchr(paren, ',');
            char *end = comma ? comma : strchr(paren, ')');
            if (end)
              snprintf(cpu, sizeof(cpu), "%.*s", (int)(end - paren), paren);
          }
        }
        fclose(mfp);
      }
      if (cpu[0])
        snprintf(name, sizeof(name), "Apple %s", cpu);
      else
        strcpy(name, "Apple GPU");
      type = "Integrated";
    } else if (pci_id[0] && gpu_lookup_lspci(pci_id, name, sizeof(name))) {
      // lspci gave us a human name.
    } else if (strcmp(driver, "i915") == 0 || strcmp(driver, "xe") == 0) {
      strcpy(name, "Intel Graphics");
    } else if (strcmp(driver, "amdgpu") == 0 || strcmp(driver, "radeon") == 0) {
      strcpy(name, "AMD Graphics");
    } else if (strcmp(driver, "nvidia") == 0 ||
               strcmp(driver, "nouveau") == 0) {
      strcpy(name, "NVIDIA GPU");
    } else if (driver[0]) {
      strncpy(name, driver, sizeof(name) - 1);
    }

    if (!type[0]) {
      // For AMD the driver is asked first (PCI_ID is "VVVV:DDDD", DDDD is the
      // device id the kernel should echo back). Whatever it can't say is left
      // to classify_gpu(), which falls back to the name.
      int apu = -1;
      if (!strcmp(driver, "amdgpu")) {
        unsigned want = 0;
        const char *colon = strchr(pci_id, ':');
        if (colon)
          want = (unsigned)strtoul(colon + 1, NULL, 16);
        apu = amdgpu_is_apu(ent->d_name, want);
      }
      type = classify_gpu(driver, name, apu);
    }

    if (!name[0])
      continue;
    int idx = gpu_add(name, type, slot);
    if (idx < 0)
      break;
    snprintf(path, sizeof(path), "/sys/class/drm/%s/device", ent->d_name);
    gpu_mem_sysfs(&gpus[idx], path);
  }
  if (d)
    closedir(d);

  gpu_nvidia();
#endif

  int first_line = fetch_line_count;
  for (int i = 0; i < gpu_count; i++)
    gpu_report(i);
  if (current_field == F_GPU && fetch_line_count > first_line)
    field_line[F_GPU] = first_line;
}

static void gather_memory(void) {
#ifdef __APPLE__
  long long total = sysctl_long("hw.memsize");
  if (total <= 0) return;

  long page_size = 4096;
  long long free_pages = 0, inactive_pages = 0, speculative_pages = 0;
  FILE *fp = popen("vm_stat 2>/dev/null", "r");
  if (fp) {
    char buf[128];
    while (fgets(buf, sizeof(buf), fp)) {
      if (sscanf(buf, "Pages free: %lld.", &free_pages) == 1) {}
      else if (sscanf(buf, "Pages inactive: %lld.", &inactive_pages) == 1) {}
      else if (sscanf(buf, "Pages speculative: %lld.", &speculative_pages) == 1) {}
      else if (strstr(buf, "page size of")) {
        sscanf(buf, "Mach Virtual Memory Statistics: (page size of %ld)", &page_size);
      }
    }
    pclose(fp);
  }
  long long avail = (free_pages + inactive_pages + speculative_pages) * page_size;

  float used_gib = (total - avail) / 1073741824.0f;
  float total_gib = total / 1073741824.0f;
  int pct = (int)((total - avail) * 100 / total);
  const char *color = pct >= 80 ? "31" : pct >= 50 ? "93" : "32";
  add_info("Memory", "%.2f GiB / %.2f GiB (\033[%sm%d%%\033[0m)", used_gib,
           total_gib, color, pct);
#else
  long long total = 0, avail = 0;
  FILE *fp = fopen("/proc/meminfo", "r");
  if (!fp)
    return;
  char buf[128];
  while (fgets(buf, sizeof(buf), fp)) {
    if (strncmp(buf, "MemTotal:", 9) == 0)
      sscanf(buf + 9, " %lld", &total);
    else if (strncmp(buf, "MemAvailable:", 13) == 0)
      sscanf(buf + 13, " %lld", &avail);
  }
  fclose(fp);
  if (total <= 0)
    return;

  float used_gib = (total - avail) / 1048576.0f;
  float total_gib = total / 1048576.0f;
  int pct = (int)((total - avail) * 100 / total);

  // Color: green <50%, yellow 50-79%, red 80%+
  const char *color = pct >= 80 ? "31" : pct >= 50 ? "93" : "32";

  add_info("Memory", "%.2f GiB / %.2f GiB (\033[%sm%d%%\033[0m)", used_gib,
           total_gib, color, pct);
#endif
}

static void gather_swap(void) {
#ifdef __APPLE__
  char swapstr[256] = "";
  if (!sysctl_str("vm.swapusage", swapstr, sizeof(swapstr)))
    return;
  float total_mb = 0, used_mb = 0;
  sscanf(swapstr, "swap on %*s (total %fM %*s %fM", &total_mb, &used_mb);
  if (total_mb <= 0) return;
  int pct = (int)(used_mb * 100 / total_mb);
  const char *color = pct >= 80 ? "31" : pct >= 50 ? "93" : "32";
  add_info("Swap", "%.2f MiB / %.2f MiB (\033[%sm%d%%\033[0m)",
           used_mb, total_mb, color, pct);
#else
  long long total = 0, free_s = 0;
  FILE *fp = fopen("/proc/meminfo", "r");
  if (!fp)
    return;
  char buf[128];
  while (fgets(buf, sizeof(buf), fp)) {
    if (strncmp(buf, "SwapTotal:", 10) == 0)
      sscanf(buf + 10, " %lld", &total);
    else if (strncmp(buf, "SwapFree:", 9) == 0)
      sscanf(buf + 9, " %lld", &free_s);
  }
  fclose(fp);
  if (total <= 0)
    return;

  long long used = total - free_s;
  int pct = (int)(used * 100 / total);
  const char *color = pct >= 80 ? "31" : pct >= 50 ? "93" : "32";

  if (total >= 1048576)
    add_info("Swap", "%.2f GiB / %.2f GiB (\033[%sm%d%%\033[0m)",
             used / 1048576.0f, total / 1048576.0f, color, pct);
  else
    add_info("Swap", "%.2f MiB / %.2f MiB (\033[%sm%d%%\033[0m)",
             used / 1024.0f, total / 1024.0f, color, pct);
#endif
}

static void gather_disk_one(const char *path) {
  struct statvfs st;
  if (statvfs(path, &st) != 0)
    return;
  if (st.f_blocks == 0)
    return;

  double total_bytes = (double)st.f_blocks * st.f_frsize;
  double free_bytes = (double)st.f_bfree * st.f_frsize;
  double used_bytes = total_bytes - free_bytes;
  int pct = (int)(used_bytes * 100 / total_bytes);
  const char *color = pct >= 80 ? "31" : pct >= 50 ? "93" : "32";

  double divisor = 1024.0 * 1024.0 * 1024.0; // GiB by default
  const char *unit = "GiB";
  if (total_bytes >= 1024.0 * 1024.0 * 1024.0 * 1024.0) {
    divisor *= 1024.0;
    unit = "TiB";
  }

  float total_val = (float)(total_bytes / divisor);
  float used_val = (float)(used_bytes / divisor);

  char label[64];
  snprintf(label, sizeof(label), "Disk (%s)", path);

  char fstype[32] = "";
#ifdef __APPLE__
  struct statfs *mnts;
  int count = getmntinfo(&mnts, MNT_NOWAIT);
  for (int i = 0; i < count; i++) {
    if (strcmp(mnts[i].f_mntonname, path) == 0) {
      strncpy(fstype, mnts[i].f_fstypename, sizeof(fstype) - 1);
      break;
    }
  }
#else
  FILE *fp = fopen("/proc/mounts", "r");
  if (fp) {
    char buf[512];
    while (fgets(buf, sizeof(buf), fp)) {
      char dev[128], mnt[128], fs[32];
      if (sscanf(buf, "%127s %127s %31s", dev, mnt, fs) == 3) {
        if (strcmp(mnt, path) == 0) {
          strncpy(fstype, fs, sizeof(fstype) - 1);
          break;
        }
      }
    }
    fclose(fp);
  }
#endif

  if (fstype[0])
    add_info(label, "%.2f %s / %.2f %s (\033[%sm%d%%\033[0m) - %s",
             used_val, unit, total_val, unit, color, pct, fstype);
  else
    add_info(label, "%.2f %s / %.2f %s (\033[%sm%d%%\033[0m)", 
             used_val, unit, total_val, unit, color, pct);
}

static void gather_disk(void) {
  gather_disk_one("/");
  for (int i = 0; i < extra_disk_count; i++)
    gather_disk_one(extra_disks[i]);
}

#if !(defined(__APPLE__) && !defined(LEGACY_IOKIT))
#define MAX_BATTERIES 16
#define BAT_NAME_SIZE 64

// Where the batteries live. A variable so the tests can point it at a fake tree.
static const char *power_supply_dir = "/sys/class/power_supply";

struct bat_entry {
  char name[BAT_NAME_SIZE];
  int peripheral;
};

// One row per battery shown, in the order of the initial pass. A row keeps
// its device and label for the whole run, so a refresh updates the same line
// for the same device however the other devices come and go.
static struct {
  char name[BAT_NAME_SIZE];
  char label[80];
} battery_rows[MAX_BATTERIES];
static int battery_row_count = 0;

static void copy_bat_name(char *dst, const char *src) {
  snprintf(dst, BAT_NAME_SIZE, "%.*s", BAT_NAME_SIZE - 1, src);
}

static void battery_path(char *out, size_t size, const char *bat_name,
                         const char *file) {
  snprintf(out, size, "%s/%s/%s", power_supply_dir, bat_name, file);
}

static int read_battery_long(const char *bat_name, const char *file,
                             long *out) {
  char path[PATH_MAX];
  battery_path(path, sizeof(path), bat_name, file);
  FILE *fp = fopen(path, "r");
  if (!fp)
    return 0;
  int ok = fscanf(fp, "%ld", out) == 1;
  fclose(fp);
  return ok;
}

// "Battery (<model>)", or "Battery (<sysfs name>)" if the device has no
// model or manufacturer to show.
static void battery_label(const char *bat_name, char *label, size_t size) {
  char path[PATH_MAX], model[64] = "";
  battery_path(path, sizeof(path), bat_name, "model_name");
  if (!try_read_first_line(path, model, sizeof(model))) {
    battery_path(path, sizeof(path), bat_name, "manufacturer");
    try_read_first_line(path, model, sizeof(model));
  }
  int len = strlen(model);
  while (len > 0 && model[len - 1] == ' ')
    model[--len] = '\0';
  snprintf(label, size, "Battery (%s)", model[0] ? model : bat_name);
}

// Prints one line for a single power_supply entry. Returns 1 if there was a
// reading to show.
static int gather_one_battery(const char *bat_name) {
  char path[PATH_MAX];
  int capacity = -1;
  char status[32] = "";

  // Prefer energy_now/energy_full for accurate percentage
  long energy_now = 0, energy_full = 0;
  read_battery_long(bat_name, "energy_now", &energy_now);
  read_battery_long(bat_name, "energy_full", &energy_full);
  if (energy_full > 0)
    capacity = (int)(energy_now * 100 / energy_full);

  // Fall back to charge_now/charge_full
  if (capacity < 0) {
    long charge_now = 0, charge_full = 0;
    read_battery_long(bat_name, "charge_now", &charge_now);
    read_battery_long(bat_name, "charge_full", &charge_full);
    if (charge_full > 0)
      capacity = (int)(charge_now * 100 / charge_full);
  }

  // Last resort: capacity file (what peripherals like mice usually expose)
  if (capacity < 0) {
    long value;
    if (read_battery_long(bat_name, "capacity", &value))
      capacity = (int)value;
  }

  battery_path(path, sizeof(path), bat_name, "status");
  try_read_first_line(path, status, sizeof(status));

  // Get time remaining estimate from power_now
  char time_str[64] = "";
  if (energy_now > 0) {
    long power_now = 0;
    read_battery_long(bat_name, "power_now", &power_now);
    // power_now is negative when discharging on some systems
    if (power_now < 0)
      power_now = -power_now;
    if (power_now > 0) {
      int mins_left = (int)((float)energy_now / power_now * 60);
      int hours = mins_left / 60;
      int mins = mins_left % 60;
      if (hours > 0)
        snprintf(time_str, sizeof(time_str), "%d hour%s, %d min%s remaining",
                 hours, hours == 1 ? "" : "s", mins, mins == 1 ? "" : "s");
      else
        snprintf(time_str, sizeof(time_str), "%d min%s remaining", mins,
                 mins == 1 ? "" : "s");
    }
  }

  if (capacity < 0)
    return 0;

  char label[80];
  battery_label(bat_name, label, sizeof(label));
  const char *color = capacity >= 50 ? "32" : capacity >= 20 ? "93" : "31";
  if (time_str[0] && status[0])
    add_info(label, "\033[%sm%d%%\033[0m (%s) [%s]", color, capacity,
             time_str, status);
  else if (status[0])
    add_info(label, "\033[%sm%d%%\033[0m [%s]", color, capacity, status);
  else
    add_info(label, "\033[%sm%d%%\033[0m", color, capacity);
  return 1;
}

// Lists the batteries under power_supply_dir: internal ones first, then
// peripherals (mice, keyboards, controllers, ...), each group sorted by name.
static int list_batteries(struct bat_entry *bats, int max) {
  DIR *psd = opendir(power_supply_dir);
  if (!psd)
    return 0;
  int n = 0;
  struct dirent *psent;
  while ((psent = readdir(psd)) && n < max) {
    if (psent->d_name[0] == '.' || strlen(psent->d_name) >= sizeof(bats[n].name))
      continue;

    char path[PATH_MAX], buf[32];
    battery_path(path, sizeof(path), psent->d_name, "type");
    if (!try_read_first_line(path, buf, sizeof(buf)) ||
        strcasecmp(buf, "Battery") != 0)
      continue; // skips AC adapters, USB-C ports, UPS, ...

    // Needs at least a capacity reading to be worth showing
    battery_path(path, sizeof(path), psent->d_name, "capacity");
    if (access(path, R_OK) != 0)
      continue;

    // scope = "Device" marks a peripheral; "System" or missing means internal
    battery_path(path, sizeof(path), psent->d_name, "scope");
    int peripheral = try_read_first_line(path, buf, sizeof(buf)) &&
                     strcasecmp(buf, "Device") == 0;

    copy_bat_name(bats[n].name, psent->d_name);
    bats[n].peripheral = peripheral;
    n++;
  }
  closedir(psd);

  // Insertion sort: internal before peripheral, then by name
  for (int i = 1; i < n; i++) {
    struct bat_entry key = bats[i];
    int j = i - 1;
    while (j >= 0 && (bats[j].peripheral > key.peripheral ||
                      (bats[j].peripheral == key.peripheral &&
                       strcmp(bats[j].name, key.name) > 0))) {
      bats[j + 1] = bats[j];
      j--;
    }
    bats[j + 1] = key;
  }
  return n;
}

// Refresh tick: update every row from the device it was created for.
//  - A device that is still listed keeps its row, whatever else changed.
//  - One that is gone gets "Disconnected" on its row. The row stays, since
//    removing it would shift every line below it.
//  - A gone device whose model comes back under another sysfs name (e.g.
//    hidpp_battery_0 -> hidpp_battery_1) takes its old row back.
//  - A device that wasn't there at startup has no row and is ignored until
//    fetch is restarted.
static void refresh_batteries(const struct bat_entry *bats, int n) {
  int claimed[MAX_BATTERIES] = {0};
  int match[MAX_BATTERIES];

  for (int r = 0; r < battery_row_count; r++) {
    match[r] = -1;
    for (int i = 0; i < n; i++)
      if (!claimed[i] && strcmp(battery_rows[r].name, bats[i].name) == 0) {
        match[r] = i;
        claimed[i] = 1;
        break;
      }
  }
  for (int r = 0; r < battery_row_count; r++) {
    if (match[r] >= 0)
      continue;
    for (int i = 0; i < n; i++) {
      char label[80];
      if (claimed[i])
        continue;
      battery_label(bats[i].name, label, sizeof(label));
      if (strcmp(label, battery_rows[r].label) == 0) {
        match[r] = i;
        claimed[i] = 1;
        copy_bat_name(battery_rows[r].name, bats[i].name);
        break;
      }
    }
  }

  for (int r = 0; r < battery_row_count; r++) {
    refresh_offset = r;
    if (match[r] < 0)
      add_info(battery_rows[r].label, "\033[90mDisconnected\033[0m");
    else if (!gather_one_battery(bats[match[r]].name))
      add_info(battery_rows[r].label, "\033[90mUnavailable\033[0m");
  }
  refresh_offset = 0;
}
#endif

static void gather_battery(void) {
#if defined(__APPLE__) && !defined(LEGACY_IOKIT)
  CFTypeRef info = IOPSCopyPowerSourcesInfo();
  if (!info) return;
  CFArrayRef sources = IOPSCopyPowerSourcesList(info);
  if (!sources || CFArrayGetCount(sources) == 0) {
    if (sources) CFRelease(sources);
    CFRelease(info);
    return;
  }
  CFDictionaryRef src = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(sources, 0));
  if (!src) { CFRelease(sources); CFRelease(info); return; }

  int capacity = -1;
  CFNumberRef capRef = CFDictionaryGetValue(src, CFSTR(kIOPSCurrentCapacityKey));
  if (capRef) CFNumberGetValue(capRef, kCFNumberIntType, &capacity);

  int isCharging = 0;
  CFBooleanRef chgRef = CFDictionaryGetValue(src, CFSTR(kIOPSIsChargingKey));
  if (chgRef) isCharging = CFBooleanGetValue(chgRef);

  int timeToEmpty = -1;
  CFNumberRef tteRef = CFDictionaryGetValue(src, CFSTR(kIOPSTimeToEmptyKey));
  if (tteRef) CFNumberGetValue(tteRef, kCFNumberIntType, &timeToEmpty);

  CFRelease(sources);
  CFRelease(info);

  if (capacity < 0) return;

  const char *status = isCharging ? "Charging" : (timeToEmpty >= 0 ? "Discharging" : "");
  char time_str[64] = "";
  if (timeToEmpty > 0 && !isCharging) {
    int h = timeToEmpty / 60, m = timeToEmpty % 60;
    if (h > 0)
      snprintf(time_str, sizeof(time_str), "%d hour%s, %d min%s remaining",
               h, h==1?"":"s", m, m==1?"":"s");
    else
      snprintf(time_str, sizeof(time_str), "%d min%s remaining", m, m==1?"":"s");
  }

  const char *color = capacity >= 50 ? "32" : capacity >= 20 ? "93" : "31";
  if (time_str[0] && status[0])
    add_info("Battery", "\033[%sm%d%%\033[0m (%s) [%s]", color, capacity, time_str, status);
  else if (status[0])
    add_info("Battery", "\033[%sm%d%%\033[0m [%s]", color, capacity, status);
  else
    add_info("Battery", "\033[%sm%d%%\033[0m", color, capacity);
#else
  struct bat_entry bats[MAX_BATTERIES];
  int n = list_batteries(bats, MAX_BATTERIES);

  if (is_refresh_pass) {
    refresh_batteries(bats, n);
    return;
  }

  // Initial pass: one row per battery that has something to show.
  battery_row_count = 0;
  int first_line = fetch_line_count;
  for (int i = 0; i < n; i++) {
    int before = fetch_line_count;
    gather_one_battery(bats[i].name);
    if (fetch_line_count == before)
      continue;
    copy_bat_name(battery_rows[battery_row_count].name, bats[i].name);
    battery_label(bats[i].name, battery_rows[battery_row_count].label,
                  sizeof(battery_rows[0].label));
    battery_row_count++;
  }

  // add_info() points the field at the last line it emitted; point it at
  // the first instead so the refresh can walk the rows from there.
  if (current_field == F_BATTERY && battery_row_count > 0)
    field_line[F_BATTERY] = first_line;
#endif
}

static void gather_powerprofile(void) {
#ifndef __APPLE__
  char profile[64] = "";

  // Kernel ACPI platform profile: simplest source, just a file read.
  // Typical values: "power saver", "balanced", "performance".
  if (!try_read_first_line("/sys/firmware/acpi/platform_profile", profile,
                           sizeof(profile))) {
    // Fall back to power-profiles-daemon, common across desktop distros.
    FILE *fp = popen("powerprofilesctl get 2>/dev/null", "r");
    if (fp) {
      if (fgets(profile, sizeof(profile), fp)) {
        int len = strlen(profile);
        while (len > 0 && (profile[len - 1] == '\n' || profile[len - 1] == '\r'))
          profile[--len] = '\0';
      }
      pclose(fp);
    }
  }

  if (!profile[0])
    return;

  // Title-case the first letter and swap hyphens for spaces, so
  // "power saver" reads as "Power saver" instead of the raw kernel value.
  if (profile[0] >= 'a' && profile[0] <= 'z')
    profile[0] -= 32;
  for (char *p = profile; *p; p++)
    if (*p == '-')
      *p = ' ';

  add_info("Power Profile", "%s", profile);
#endif
}

static void gather_terminal(void) {
  char term[64] = "";
  // Try TERM_PROGRAM first, then walk up the process tree
  char *tp = getenv("TERM_PROGRAM");
  if (tp && tp[0]) {
    strncpy(term, tp, sizeof(term) - 1);
  } else if (getenv("KITTY_WINDOW_ID")) {
    strcpy(term, "kitty");
  } else if (getenv("ALACRITTY_LOG")) {
    strcpy(term, "alacritty");
  } else if (getenv("WEZTERM_PANE")) {
    strcpy(term, "wezterm");
  } else if (getenv("GHOSTTY_RESOURCES_DIR")) {
    strcpy(term, "ghostty");
  } else if (getenv("TERMINAL_EMULATOR")) {
    strncpy(term, getenv("TERMINAL_EMULATOR"), sizeof(term) - 1);
  } else {
#ifdef __APPLE__
    // Walk up the process tree using sysctl
    pid_t pid = getpid();
    for (int depth = 0; depth < 4; depth++) {
      struct kinfo_proc kp;
      size_t klen = sizeof(kp);
      int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
      if (sysctl(mib, 4, &kp, &klen, NULL, 0) != 0) break;
      pid_t ppid = kp.kp_eproc.e_ppid;
      if (ppid <= 0) break;
      pid = ppid;

      mib[3] = pid;
      klen = sizeof(kp);
      if (sysctl(mib, 4, &kp, &klen, NULL, 0) != 0) break;
      strncpy(term, kp.kp_proc.p_comm, sizeof(term) - 1);
      term[sizeof(term) - 1] = '\0';

      if (term[0] && strcmp(term, "bash") != 0 && strcmp(term, "zsh") != 0 &&
          strcmp(term, "sh") != 0 && strcmp(term, "dash") != 0 &&
          strcmp(term, "fish") != 0 && strcmp(term, "nu") != 0 &&
          strcmp(term, "elvish") != 0 && strcmp(term, "xonsh") != 0 &&
          strcmp(term, "tcsh") != 0 && strcmp(term, "csh") != 0)
        break;
      term[0] = '\0';
    }
#else
    // Walk up the process tree by reading /proc directly
    pid_t pid = getpid();
    for (int depth = 0; depth < 4; depth++) {
      // Get PPID from /proc/<pid>/status
      char path[64];
      snprintf(path, sizeof(path), "/proc/%d/status", pid);
      FILE *fp = fopen(path, "r");
      if (!fp) break;
      pid_t ppid = 0;
      char buf[128];
      while (fgets(buf, sizeof(buf), fp)) {
        if (sscanf(buf, "PPid:\t%d", &ppid) == 1)
          break;
      }
      fclose(fp);
      if (ppid <= 0) break;
      pid = ppid;

      // Get command name from /proc/<pid>/comm
      snprintf(path, sizeof(path), "/proc/%d/comm", pid);
      fp = fopen(path, "r");
      if (!fp) break;
      if (!fgets(term, sizeof(term), fp)) { fclose(fp); break; }
      fclose(fp);
      int len = strlen(term);
      while (len > 0 && (term[len - 1] == '\n' || term[len - 1] == '\r'))
        term[--len] = '\0';

      // If we found a non-shell, stop
      if (term[0] && strcmp(term, "bash") != 0 && strcmp(term, "zsh") != 0 &&
          strcmp(term, "sh") != 0 && strcmp(term, "dash") != 0 &&
          strcmp(term, "fish") != 0 && strcmp(term, "nu") != 0 &&
          strcmp(term, "elvish") != 0 && strcmp(term, "xonsh") != 0 &&
          strcmp(term, "tcsh") != 0 && strcmp(term, "csh") != 0)
        break;
      term[0] = '\0';
    }
#endif
  }
  if (term[0]) {
    char version[64] = "";
    get_cmd_version(term, version, sizeof(version));
    if (version[0])
      add_info("Terminal", "%s %s", term, version);
    else
      add_info("Terminal", "%s", term);
  }
}

#ifndef __APPLE__
static int iface_is_wireless(const char *name) {
  char path[128];
  snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", name);
  DIR *d = opendir(path);
  if (d) {
    closedir(d);
    return 1;
  }
  return 0;
}
#endif

// Best-effort human label for an interface. Falls back to the raw name
// wrapped in "Local IP (...)" for anything unrecognized.
static void iface_label(const char *name, int is_default, char *out, int outlen) {
  const char *kind = NULL;

  if (strncmp(name, "tailscale", 9) == 0)
    kind = "Tailscale";
  else if (strncmp(name, "zt", 2) == 0)
    kind = "ZeroTier";
  else if (strncmp(name, "wg", 2) == 0)
    kind = "WireGuard";
  else if (strncmp(name, "ppp", 3) == 0)
    kind = "PPP";
  else if (strncmp(name, "docker", 6) == 0 || strncmp(name, "br-", 3) == 0 ||
           strncmp(name, "veth", 4) == 0 || strncmp(name, "virbr", 5) == 0)
    kind = "Virtual";
  else if (strncmp(name, "utun", 4) == 0 || strncmp(name, "tun", 3) == 0 ||
           strncmp(name, "tap", 3) == 0)
    kind = "VPN";
#ifdef __APPLE__
  else if (strncmp(name, "en", 2) == 0)
    kind = is_default ? "Wi-Fi/Ethernet" : NULL;
#else
  else if (iface_is_wireless(name))
    kind = "Wi-Fi";
  else if (strncmp(name, "eth", 3) == 0 || strncmp(name, "en", 2) == 0)
    kind = "Ethernet";
#endif

  if (kind)
    snprintf(out, outlen, "%s (%s)", kind, name);
  else
    snprintf(out, outlen, "Local IP (%s)", name);
}

static int get_default_route_iface(char *out, int outlen) {
#ifdef __APPLE__
  FILE *fp = popen("route -n get default 2>/dev/null", "r");
  if (!fp)
    return 0;
  char buf[256];
  int found = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    char *p = strstr(buf, "interface:");
    if (p) {
      p += 10;
      while (*p == ' ')
        p++;
      int len = strlen(p);
      while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' || p[len - 1] == ' '))
        p[--len] = '\0';
      if (len > 0 && len < outlen) {
        memcpy(out, p, len + 1);
        found = 1;
      }
      break;
    }
  }
  pclose(fp);
  return found;
#else
  FILE *fp = fopen("/proc/net/route", "r");
  if (!fp)
    return 0;
  char line[256];
  int found = 0;
  unsigned long best_metric = ULONG_MAX;
  if (!fgets(line, sizeof(line), fp)) { // skip header
    fclose(fp);
    return 0;
  }
  while (fgets(line, sizeof(line), fp)) {
    char iface[64];
    unsigned long dest, metric;
    if (sscanf(line, "%63s %lx %*x %*x %*d %*d %lu", iface, &dest, &metric) == 3) {
      if (dest == 0 && metric < best_metric) {
        best_metric = metric;
        strncpy(out, iface, outlen - 1);
        out[outlen - 1] = '\0';
        found = 1;
      }
    }
  }
  fclose(fp);
  return found;
#endif
}

static void gather_ip(void) {
  char default_iface[64] = "";
  get_default_route_iface(default_iface, sizeof(default_iface));

  struct ifaddrs *ifa_list, *ifa;
  if (getifaddrs(&ifa_list) != 0)
    return;

  struct {
    char name[64];
    char addr[80];
    int is_default;
  } entries[16];
  int n = 0;

  for (ifa = ifa_list; ifa && n < 16; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
      continue;
#ifdef __APPLE__
    if (strcmp(ifa->ifa_name, "lo0") == 0)
#else
    if (strcmp(ifa->ifa_name, "lo") == 0)
#endif
      continue;

    struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
    char addr[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &sa->sin_addr, addr, sizeof(addr));

    struct sockaddr_in *mask = (struct sockaddr_in *)ifa->ifa_netmask;
    unsigned int bits = 0;
    if (mask) {
      unsigned int m = ntohl(mask->sin_addr.s_addr);
      while (m & 0x80000000) {
        bits++;
        m <<= 1;
      }
    }

    strncpy(entries[n].name, ifa->ifa_name, sizeof(entries[n].name) - 1);
    entries[n].name[sizeof(entries[n].name) - 1] = '\0';
    if (bits > 0)
      snprintf(entries[n].addr, sizeof(entries[n].addr), "%s/%u", addr, bits);
    else
      snprintf(entries[n].addr, sizeof(entries[n].addr), "%s", addr);
    entries[n].is_default = default_iface[0] && strcmp(ifa->ifa_name, default_iface) == 0;
    n++;
  }
  freeifaddrs(ifa_list);

  for (int pass = 1; pass >= 0; pass--) {
    for (int i = 0; i < n; i++) {
      if (entries[i].is_default != pass)
        continue;
      char lbl[64];
      iface_label(entries[i].name, entries[i].is_default, lbl, sizeof(lbl));
      add_info(lbl, "%s", entries[i].addr);
    }
  }
}

static void gather_locale(void) {
  char *lang = getenv("LANG");
  if (lang && lang[0])
    add_info("Locale", "%s", lang);
}

static int read_ini_key(const char *path, const char *section, const char *key,
                        char *out, int maxlen) {
  FILE *fp = fopen(path, "r");
  if (!fp)
    return 0;
  char buf[512];
  size_t keylen = strlen(key);
  size_t seclen = section ? strlen(section) : 0;
  int in_section = section ? 0 : 1;
  int found = 0;
  while (fgets(buf, sizeof(buf), fp)) {
    char *line = buf;
    while (*line == ' ' || *line == '\t')
      line++;
    int len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t'))
      line[--len] = '\0';
    if (line[0] == '[') {
      if (section)
        in_section = strncmp(line + 1, section, seclen) == 0 &&
                     line[1 + seclen] == ']';
      continue;
    }
    if (!in_section || strncmp(line, key, keylen) != 0)
      continue;
    char *val = line + keylen;
    while (*val == ' ' || *val == '\t')
      val++;
    if (*val != '=')
      continue;
    val++;
    while (*val == ' ' || *val == '\t')
      val++;
    int vlen = strlen(val);
    if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') ||
                      (val[0] == '\'' && val[vlen - 1] == '\''))) {
      val[vlen - 1] = '\0';
      val++;
      vlen -= 2;
    }
    if (vlen > 0 && vlen < maxlen) {
      memcpy(out, val, vlen + 1);
      found = 1;
    }
    break;
  }
  fclose(fp);
  return found;
}

static int read_gtk3_setting(const char *key, char *out, int maxlen) {
  const char *home = getenv("HOME");
  if (!home)
    return 0;
  char path[512];
  snprintf(path, sizeof(path), "%s/.config/gtk-3.0/settings.ini", home);
  return read_ini_key(path, NULL, key, out, maxlen);
}

static int read_gtk2_setting(const char *key, char *out, int maxlen) {
  const char *home = getenv("HOME");
  if (!home)
    return 0;
  char path[512];
  snprintf(path, sizeof(path), "%s/.gtkrc-2.0", home);
  if (read_ini_key(path, NULL, key, out, maxlen))
    return 1;
  snprintf(path, sizeof(path), "%s/.config/gtk-2.0/gtkrc", home);
  return read_ini_key(path, NULL, key, out, maxlen);
}

static void read_gtk_setting(const char *key, char *out, int maxlen) {
  read_gtk3_setting(key, out, maxlen);
}

static int qtct_conf_path(char *out, size_t outsz) {
  const char *home = getenv("HOME");
  if (!home)
    return 0;
  static const char *variants[] = {"qt6ct/qt6ct.conf", "qt5ct/qt5ct.conf",
                                   NULL};
  const char *platform = getenv("QT_QPA_PLATFORMTHEME");
  if (platform && strncmp(platform, "qt", 2) == 0) {
    snprintf(out, outsz, "%s/.config/%s/%s.conf", home, platform, platform);
    if (access(out, R_OK) == 0)
      return 1;
  }
  for (int i = 0; variants[i]; i++) {
    snprintf(out, outsz, "%s/.config/%s", home, variants[i]);
    if (access(out, R_OK) == 0)
      return 1;
  }
  return 0;
}

static int read_kdeglobals(const char *section, const char *key, char *out,
                           int maxlen) {
  const char *home = getenv("HOME");
  if (!home)
    return 0;
  char path[512];
  snprintf(path, sizeof(path), "%s/.config/kdeglobals", home);
  return read_ini_key(path, section, key, out, maxlen);
}

static void qt_theme(char *out, int maxlen) {
  char path[512];
  if (qtct_conf_path(path, sizeof(path)) &&
      read_ini_key(path, "Appearance", "style", out, maxlen) && out[0])
    return;
  if (read_kdeglobals("KDE", "widgetStyle", out, maxlen) && strstr(out, "ct-style"))
    out[0] = '\0';
}

static void qt_icons(char *out, int maxlen) {
  char path[512];
  if (qtct_conf_path(path, sizeof(path)) &&
      read_ini_key(path, "Appearance", "icon_theme", out, maxlen) && out[0])
    return;
  read_kdeglobals("Icons", "Theme", out, maxlen);
}

static void font_pt_format(char *font, size_t fontsz) {
  char *last = strrchr(font, ' ');
  if (!last || !last[1])
    return;
  for (const char *p = last + 1; *p; p++)
    if (*p < '0' || *p > '9')
      return;
  char size[16];
  snprintf(size, sizeof(size), "%s", last + 1);
  size_t room = fontsz - (size_t)(last - font);
  snprintf(last, room, " (%spt)", size);
}

static void qt_font(char *out, int maxlen) {
  char path[512];
  char raw[192] = "";
  if (!qtct_conf_path(path, sizeof(path)))
    return;
  if (!read_ini_key(path, "Fonts", "general", raw, sizeof(raw)) || !raw[0])
    return;
  char *comma = strchr(raw, ',');
  if (!comma)
    return;
  *comma = '\0';
  char *size = comma + 1;
  char *end = strchr(size, ',');
  if (end)
    *end = '\0';
  snprintf(out, maxlen, "%s (%spt)", raw, size);
}

static void append_tagged(char *dst, size_t dstsz, const char *val,
                          const char *tag) {
  if (!val[0])
    return;
  size_t n = strlen(dst);
  snprintf(dst + n, dstsz - n, "%s%s [%s]", n ? ", " : "", val, tag);
}

static void append_gtk_pair(char *dst, size_t dstsz, const char *gtk2,
                            const char *gtk3) {
  if (gtk2[0] && gtk3[0] && strcmp(gtk2, gtk3) == 0) {
    append_tagged(dst, dstsz, gtk3, "GTK2/3");
    return;
  }
  append_tagged(dst, dstsz, gtk2, "GTK2");
  append_tagged(dst, dstsz, gtk3, "GTK3");
}

static void gather_theme(void) {
#ifdef __APPLE__
  char style[64] = "";
  FILE *fp = popen("defaults read -g AppleInterfaceStyle 2>/dev/null", "r");
  if (fp) {
    if (fgets(style, sizeof(style), fp)) {
      int len = strlen(style);
      while (len > 0 && (style[len-1]=='\n'||style[len-1]=='\r')) style[--len]='\0';
    }
    pclose(fp);
  }
  if (style[0])
    add_info("Theme", "%s", style);
  else
    add_info("Theme", "Light");
#else
  char qt[64] = "", gtk2[64] = "", gtk3[64] = "", out[256] = "";
  qt_theme(qt, sizeof(qt));
  read_gtk2_setting("gtk-theme-name", gtk2, sizeof(gtk2));
  read_gtk3_setting("gtk-theme-name", gtk3, sizeof(gtk3));
  append_tagged(out, sizeof(out), qt, "Qt");
  append_gtk_pair(out, sizeof(out), gtk2, gtk3);
  if (out[0])
    add_info("Theme", "%s", out);
#endif
}

static void gather_icons(void) {
#ifdef __APPLE__
  add_info("Icons", "System");
#else
  char qt[64] = "", gtk2[64] = "", gtk3[64] = "", out[256] = "";
  qt_icons(qt, sizeof(qt));
  read_gtk2_setting("gtk-icon-theme-name", gtk2, sizeof(gtk2));
  read_gtk3_setting("gtk-icon-theme-name", gtk3, sizeof(gtk3));
  append_tagged(out, sizeof(out), qt, "Qt");
  append_gtk_pair(out, sizeof(out), gtk2, gtk3);
  if (out[0])
    add_info("Icons", "%s", out);
#endif
}

static void gather_font(void) {
#ifdef __APPLE__
  char font[128] = "";
  FILE *fp = popen("defaults read NSGlobalDomain AppleFont 2>/dev/null", "r");
  if (fp) {
    if (fgets(font, sizeof(font), fp)) {
      int len = strlen(font);
      while (len > 0 && (font[len-1]=='\n'||font[len-1]=='\r')) font[--len]='\0';
    }
    pclose(fp);
  }
  if (font[0])
    add_info("Font", "%s", font);
#else
  char qt[128] = "", gtk2[128] = "", gtk3[128] = "", out[448] = "";
  qt_font(qt, sizeof(qt));
  read_gtk2_setting("gtk-font-name", gtk2, sizeof(gtk2));
  read_gtk3_setting("gtk-font-name", gtk3, sizeof(gtk3));
  font_pt_format(gtk2, sizeof(gtk2));
  font_pt_format(gtk3, sizeof(gtk3));
  append_tagged(out, sizeof(out), qt, "Qt");
  append_gtk_pair(out, sizeof(out), gtk2, gtk3);
  if (out[0])
    add_info("Font", "%s", out);
#endif
}

static void gather_cursor(void) {
#ifndef __APPLE__
  char cursor[64] = "";
  read_gtk_setting("gtk-cursor-theme-name", cursor, sizeof(cursor));
  if (cursor[0]) {
    char size[16] = "";
    read_gtk_setting("gtk-cursor-theme-size", size, sizeof(size));
    if (size[0])
      add_info("Cursor", "%s (%spx)", cursor, size);
    else
      add_info("Cursor", "%s", cursor);
  }
#endif
}

// Render buffers, one entry per sub-cell: z-buffer (0 = empty), luminance, color
#define SUB_H (MAX_HEIGHT * MAX_SUB_ROWS)
#define SUB_W (ANIM_WIDTH * MAX_SUB_COLS)
static float zbuf[SUB_H][SUB_W];
static float lumbuf[SUB_H][SUB_W];
static int colorbuf[SUB_H][SUB_W];

static void clear_buf(void) {
  int n = render_height * sub_rows * SUB_W;
  memset(zbuf, 0, n * sizeof(float));
  memset(lumbuf, 0, n * sizeof(float));
  memset(colorbuf, 0, n * sizeof(int));
}

// Collapse one cell's sub-samples into a glyph, comparing the two ways the
// cell can be drawn against the ink it should carry: the sub-cell block is
// always full ink over the part it covers, the ramp spreads a lighter shade
// over the whole cell. Picking by ink keeps crisp edges where the surface is
// lit and stops dim edges from ringing the logo in a bright outline.
// Returns NULL for an empty cell.
static const char *cell_glyph(int row, int col, int smax, int *color_out,
                             int *width_out) {
  *width_out = 1;
  int x0 = col * sub_cols, y0 = row * sub_rows;
  int total = sub_rows * sub_cols;
  int mask = 0, bit = 0, n = 0;
  float lsum = 0.0f, best = 0.0f;
  for (int sr = 0; sr < sub_rows; sr++) {
    for (int sc = 0; sc < sub_cols; sc++, bit++) {
      float z = zbuf[y0 + sr][x0 + sc];
      if (z <= 0.0f)
        continue;
      mask |= 1 << bit;
      lsum += lumbuf[y0 + sr][x0 + sc];
      n++;
      if (z > best) {
        best = z;
        *color_out = colorbuf[y0 + sr][x0 + sc];
      }
    }
  }
  if (!n)
    return NULL;

  float coverage = (float)n / total;
  float ink = lsum / n * coverage;
  // Round to the nearest step: truncating biases every cell one level lighter
  // and leaves the top of the ramp unreachable
  int ci = (int)(ink * smax + 0.5f);
  if (ci < 0)
    ci = 0;
  if (ci > smax)
    ci = smax;
  if (mask != (1 << total) - 1 &&
      fabsf(coverage - ink) <= fabsf((ci + 1.0f) / shading_count - ink))
    return sub_rows == 3 ? sextant_glyphs[mask] : quadrant_glyphs[mask];
  // A wide glyph owns the following column. Never emit half at the edge.
  if (col + shading_widths[ci] > anim_width)
    return NULL;
  *width_out = shading_widths[ci];
  return shading_chars[ci];
}

// Sizing + layout, shared by startup and SIGWINCH so a resize reproduces
// the startup look instead of inheriting whatever the terminal height is.
// Name the binary was invoked as, so "3dfetch --help" says "3dfetch".
static const char *prog_name = "fetch";

static void set_prog_name(const char *argv0) {
  if (!argv0 || !*argv0)
    return;
  const char *base = strrchr(argv0, '/');
  prog_name = base ? base + 1 : argv0;
  if (!*prog_name)
    prog_name = "fetch";
}

// Wide terminals get the full 60-col canvas beside the info; medium ones
// shrink the canvas to keep the info intact; phone-width ones stack the
// info below the logo. Info lines clip instead of wrapping.
static void apply_layout(int show_info, int rickroll) {
  int rows = term_rows; 
  int cols = term_cols;
  if (rows > 1)
    rows--; // leave 1 row margin to prevent scroll-jitter

  // Ideal height: config/flag override > auto-fit to info lines > default.
  // The rickroll wants the picture plus the line under it.
  int ideal = rickroll ? RICK_FRAME_ROWS + 1 : (int)(36 * size_scale);
  if (config_height > 0) {
    ideal = config_height;
  } else if (show_info && fetch_line_count > 0) {
    int info_height = fetch_line_count + 2;
    if (ideal < info_height)
      ideal = info_height;
  }
  if (ideal < 20)
    ideal = 20;
  if (ideal > MAX_HEIGHT)
    ideal = MAX_HEIGHT;

  render_height = ideal;
  anim_width = rickroll ? RICK_FRAME_COLS : ANIM_WIDTH;
  layout_stacked = 0;
  info_clip_cols = -1;
  stacked_info_rows = 0;

  if (cols <= 0) { // no width info (not a tty): cap height only
    if (rows > 0 && render_height > rows)
      render_height = rows;
    logo_height = render_height;
    return;
  }

  int info_cols = 0;
  if (show_info)
    for (int i = 0; i < fetch_line_count; i++) {
      int w = visible_width(fetch_lines[i]);
      if (w > info_cols)
        info_cols = w;
    }

  int target_w = rickroll ? RICK_FRAME_COLS : ANIM_WIDTH;
  if (show_info && cols < target_w + GAP + info_cols) {
    // Full canvas + info doesn't fit: give the info what it needs and
    // shrink the canvas, unless that leaves the canvas unreadable —
    // then stack the info below a full-width logo instead.
    anim_width = cols - GAP - info_cols;
    // The picture can give up a few columns of background to keep the info
    // next to it, but not enough that Rick gets cut. Past that, stack.
    int min_w = rickroll ? RICK_FRAME_COLS * 4 / 5 : 20;
    if (anim_width < min_w) {
      layout_stacked = 1;
      anim_width = cols < target_w ? cols : target_w;
    }
  } else if (anim_width > cols) {
    anim_width = cols;
  }

  // The projection needs ~5/3 the columns of its rows; shrink the logo on
  // narrow canvases instead of clipping its sides. Only the logo shrinks:
  // render_height keeps covering the info lines so none are dropped.
  int wcap = anim_width * 3 / 5;

  if (layout_stacked) {
    if (rickroll) {
      // The picture takes about three quarters of the screen and the info
      // gets the rest, so a stacked layout still shows most of the fields
      // without cutting Rick's face off.
      int want = rows > 0 ? rows * 3 / 4 : RICK_FRAME_ROWS + 1;
      if (want < 20)
        want = rows > 0 ? rows : RICK_FRAME_ROWS + 1;
      if (want > RICK_FRAME_ROWS + 1)
        want = RICK_FRAME_ROWS + 1;
      render_height = want;
    } else if (render_height > wcap) {
      render_height = wcap;
    }
    stacked_info_rows = fetch_line_count;
    if (rows > 0) {
      int budget = rows - fetch_line_count - 1; // 1 spacer row
      if (budget < render_height && !rickroll)
        render_height = budget;
      if (render_height < 6)
        render_height = 0; // too small to read: show info only
      int info_budget = rows - (render_height ? render_height + 1 : 0);
      if (stacked_info_rows > info_budget)
        stacked_info_rows = info_budget < 0 ? 0 : info_budget;
    }
    logo_height = render_height;
    info_clip_cols = cols;
  } else {
    if (show_info)
      info_clip_cols = cols - anim_width - GAP;
    if (rows > 0 && render_height > rows)
      render_height = rows;
    logo_height = render_height > wcap ? wcap : render_height;
    if (!show_info)
      render_height = logo_height; // no info: no point in blank rows
  }
}

// --- The rickroll ---
// --nggyu swaps the spinning logo for Rick.

#define RICK_C_NOTE 5
#define RICK_C_LYRIC 6
#define RICK_NOTE_A '\x01'
#define RICK_NOTE_B '\x02'

static char rick_cell[MAX_HEIGHT][RICK_FRAME_COLS];
static int rick_color[MAX_HEIGHT][RICK_FRAME_COLS];

static const char *note_color = "\033[1;33m";
static const char *lyric_color = "\033[1;97m";

static const char *rick_shades[5] = {
    "\033[38;2;44;62;92m",
    "\033[38;2;222;235;250m",
    "\033[38;2;170;196;228m",
    "\033[38;2;116;144;186m",
    "\033[38;2;76;100;140m",
};

static int rick_shade(char c) {
  switch (c) {
    case '.': case ',': case ':': case ';': case '\'': return 0;
    case 'l': case 'c': return 1;
    case 'o': case 'O': case '0': case 'x': return 2;
    case 'd': case 'X': case 'k': case 'K': return 3;
    default: return 4;
  }
}

static void build_rickroll(long long tick) {
  for (int i = 0; i < render_height; i++) {
    memset(rick_cell[i], 0, anim_width);
    memset(rick_color[i], 0, anim_width * sizeof(int));
  }

  // One frame every 120ms, independent of --speed.
  int f = (int)((tick / 120000) % RICK_FRAME_COUNT);
  const char *const *art = rick_frames[f];
  int art_x = (anim_width - RICK_FRAME_COLS) / 2;
  int block_h = RICK_FRAME_ROWS + 1;
  int art_y = 0;
  if (render_height > block_h)
    art_y = (render_height - block_h) / 2;
  int lyric_row = art_y + RICK_FRAME_ROWS;
  if (lyric_row >= render_height)
    lyric_row = render_height - 1;

  for (int r = 0; r < RICK_FRAME_ROWS; r++) {
    int y = art_y + r;
    if (y < 0 || y >= lyric_row || y >= MAX_HEIGHT)
      continue;
    const char *line = art[r];
    for (int c = 0; c < RICK_FRAME_COLS && line[c]; c++) {
      int x = art_x + c;
      if (x < 0 || x >= anim_width)
        continue;
      if (line[c] == ' ')
        continue;
      rick_cell[y][x] = line[c];
      rick_color[y][x] = rick_shade(line[c]);
    }
  }

  static const int note_x[4] = {84, 86, 88, 85};
  for (int n = 0; n < 4; n++) {
    int x = art_x + note_x[n] + ((f / 2 + n) % 3);
    int y = art_y + 1 + n + ((f / 3) % 2);
    if (y < 0)
      y = n;
    if (x < 0 || x >= anim_width || y >= lyric_row || y >= MAX_HEIGHT)
      continue;
    rick_cell[y][x] = (n % 2) ? RICK_NOTE_B : RICK_NOTE_A;
    rick_color[y][x] = RICK_C_NOTE;
  }

  const char *text = "got rickrolled lmao";
  int len = (int)strlen(text);
  int tx = (anim_width - len) / 2;
  for (int c = 0; c < len; c++) {
    int x = tx + c;
    if (x < 0 || x >= anim_width)
      continue;
    rick_cell[lyric_row][x] = text[c];
    rick_color[lyric_row][x] = RICK_C_LYRIC;
  }
}

static void build_points(void) {
  const float sx = 0.07f;
  const float sy = 0.14f;
  const float cx = (logo_cols - 1) * 0.5f;
  const float cy = (logo_rows - 1) * 0.5f;
  int Z_LAYERS = (int)(6 * size_scale);
  if (Z_LAYERS < 6)
    Z_LAYERS = 6;

  float(*hmap)[MAX_LOGO_COLS] = malloc(sizeof(float[MAX_LOGO_ROWS][MAX_LOGO_COLS]));
  float(*gnx)[MAX_LOGO_COLS] = malloc(sizeof(float[MAX_LOGO_ROWS][MAX_LOGO_COLS]));
  float(*gny)[MAX_LOGO_COLS] = malloc(sizeof(float[MAX_LOGO_ROWS][MAX_LOGO_COLS]));
  float(*gnz)[MAX_LOGO_COLS] = malloc(sizeof(float[MAX_LOGO_ROWS][MAX_LOGO_COLS]));
  if (!hmap || !gnx || !gny || !gnz) {
    free(hmap); free(gnx); free(gny); free(gnz);
    POINT_COUNT = 0;
    return;
  }

  for (int r = 0; r < logo_rows; r++) {
    for (int c = 0; c < logo_cols; c++) {
      if (c < logo_cell_counts[r])
        hmap[r][c] = char_weight_utf8(logo_cells[r][c]);
      else
        hmap[r][c] = 0.0f;
    }
  }

  // Auto-scale depth when user hasn't set it explicitly.
  // Logos with low height variance look flat — boost depth to compensate.
  if (!depth_user_set) {
    float sum = 0, sum2 = 0;
    int n = 0;
    for (int r = 0; r < logo_rows; r++)
      for (int c = 0; c < logo_cols; c++)
        if (hmap[r][c] > 0.0f) {
          sum += hmap[r][c];
          sum2 += hmap[r][c] * hmap[r][c];
          n++;
        }
    if (n > 0) {
      float mean = sum / n;
      float variance = sum2 / n - mean * mean;
      float stddev = sqrtf(variance > 0 ? variance : 0);
      // stddev ranges ~0.05 (flat/uniform) to ~0.3 (high contrast).
      // Scale depth inversely: flat logos get up to 3x depth boost.
      if (stddev < 0.25f) {
        float boost = 1.0f + 2.0f * (0.25f - stddev) / 0.25f;
        config_depth *= boost;
      }
    }
  }

  const float zmax = 0.18f * config_depth;

  for (int r = 0; r < logo_rows; r++) {
    for (int c = 0; c < logo_cols; c++) {
      if (hmap[r][c] <= 0.0f) {
        gnx[r][c] = gny[r][c] = 0;
        gnz[r][c] = 1;
        continue;
      }
      float dhdx = 0, dhdy = 0;
      if (c > 0 && c < logo_cols - 1)
        dhdx = (hmap[r][c + 1] - hmap[r][c - 1]) * 0.5f;
      else if (c == 0 && logo_cols > 1)
        dhdx = hmap[r][c + 1] - hmap[r][c];
      else if (c > 0)
        dhdx = hmap[r][c] - hmap[r][c - 1];

      if (r > 0 && r < logo_rows - 1)
        dhdy = (hmap[r + 1][c] - hmap[r - 1][c]) * 0.5f;
      else if (r == 0 && logo_rows > 1)
        dhdy = hmap[r + 1][c] - hmap[r][c];
      else if (r > 0)
        dhdy = hmap[r][c] - hmap[r - 1][c];

      dhdx /= sx;
      dhdy /= sy;

      float nnx = -dhdx;
      float nny = dhdy;
      float nnz = 1.0f;
      float l = sqrtf(nnx * nnx + nny * nny + nnz * nnz);
      gnx[r][c] = nnx / l;
      gny[r][c] = nny / l;
      gnz[r][c] = nnz / l;
    }
  }

  // Subdivide grid for larger sizes to avoid gaps. Sub-cell modes sample a
  // finer grid, so they need proportionally more points to fill it.
  int subdiv = (int)(size_scale * sub_rows);
  if (subdiv < sub_rows)
    subdiv = sub_rows;

  int idx = 0;
  for (int row = 0; row < logo_rows; row++) {
    for (int col = 0; col < logo_cols; col++) {
      float h = hmap[row][col];
      if (h <= 0.0f)
        continue;

      for (int sr = 0; sr < subdiv; sr++) {
        for (int sc = 0; sc < subdiv; sc++) {
          float frow = row + (float)sr / subdiv;
          float fcol = col + (float)sc / subdiv;

          // Interpolate height from neighbors
          float ih = h;
          if (sr > 0 || sc > 0) {
            float fr = (float)sr / subdiv;
            float fc = (float)sc / subdiv;
            int nr = row + (sr > 0 ? 1 : 0);
            int nc = col + (sc > 0 ? 1 : 0);
            if (nr >= logo_rows)
              nr = logo_rows - 1;
            if (nc >= logo_cols)
              nc = logo_cols - 1;
            float h00 = hmap[row][col];
            float h10 = hmap[nr][col];
            float h01 = hmap[row][nc];
            float h11 = hmap[nr][nc];
            ih = h00 * (1 - fr) * (1 - fc) + h10 * fr * (1 - fc) +
                 h01 * (1 - fr) * fc + h11 * fr * fc;
            if (ih <= 0.0f)
              continue;
          }

          float ox = (fcol - cx) * sx;
          float oy = (cy - frow) * sy;
          float zr = ih * zmax;

          // Only add side layers for interior cells. Edge cells
          // (adjacent to empty space) only get front + back to avoid
          // "tail" artifacts during rotation.
          int is_edge = 0;
          for (int dr = -1; dr <= 1 && !is_edge; dr++) {
            for (int dc = -1; dc <= 1 && !is_edge; dc++) {
              if (dr == 0 && dc == 0)
                continue;
              int nr = row + dr, nc = col + dc;
              float nh = 0;
              if (nr >= 0 && nr < logo_rows && nc >= 0 && nc < logo_cols)
                nh = hmap[nr][nc];
              if (nh <= 0.0f)
                is_edge = 1;
            }
          }
          int thin_edge = is_edge && !config_solid_edges;
          int layers = (thin_edge || ih < 0.15f) ? 2 : Z_LAYERS;

          for (int k = 0; k < layers; k++) {
            if (idx >= MAX_POINTS)
              break;
            float t = ((float)k / (layers - 1)) - 0.5f;
            PX[idx] = ox;
            PY[idx] = oy;
            PZ[idx] = t * 2.0f * zr;
            // Uncolored logos are two-toned by which surface the point sits
            // on: the front and back faces take the inner color, the extruded
            // sides the outer one. Keying it off the source character weight
            // instead, as this used to, splits logos wherever their ASCII art
            // happens to change density — which is nowhere in particular.
            PCOLOR[idx] = logo_has_ansi ? logo_cell_color[row][col]
                                        : (k == 0 || k == layers - 1);

            if (k == 0) {
              NX[idx] = gnx[row][col];
              NY[idx] = gny[row][col];
              NZ[idx] = -gnz[row][col];
            } else if (k == layers - 1) {
              NX[idx] = gnx[row][col];
              NY[idx] = gny[row][col];
              NZ[idx] = gnz[row][col];
            } else {
              float ex = 0, ey = 0;
              for (int dr = -1; dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                  if (dr == 0 && dc == 0)
                    continue;
                  int nr = row + dr, nc = col + dc;
                  float nh = 0;
                  if (nr >= 0 && nr < logo_rows && nc >= 0 && nc < logo_cols)
                    nh = hmap[nr][nc];
                  if (nh < h) {
                    ex += (float)dc;
                    ey += (float)(-dr);
                  }
                }
              }
              float el = sqrtf(ex * ex + ey * ey);
              if (el > 1e-6f) {
                ex /= el;
                ey /= el;
              }
              float tn = ((float)k / (layers - 1)) * 2.0f - 1.0f;
              float side = sqrtf(1.0f - tn * tn);
              NX[idx] = ex * side;
              NY[idx] = ey * side;
              NZ[idx] = tn;
            }
            idx++;
          }
        }
      }
    }
  }
  POINT_COUNT = idx;
  free(hmap);
  free(gnx);
  free(gny);
  free(gnz);
}

// Default colors: bold magenta (outer) + bold white (inner)
static const char *color_inner = "\033[1;37m";
static const char *color_outer = "\033[1;35m";

static void set_distro_colors(const char *distro) {
  if (strcasecmp(distro, "gentoo") == 0) {
    color_outer = "\033[1;35m";
    color_inner = "\033[1;37m";
  } else if (strcasecmp(distro, "arch") == 0) {
    color_outer = "\033[1;36m";
    color_inner = "\033[1;36m";
  } else if (strcasecmp(distro, "ubuntu") == 0) {
    color_outer = "\033[1;31m";
    color_inner = "\033[1;37m";
  } else if (strcasecmp(distro, "debian") == 0) {
    color_outer = "\033[1;31m";
    color_inner = "\033[1;37m";
  } else if (strcasecmp(distro, "asahi") == 0 ||
             strcasecmp(distro, "asahi2") == 0 ||
             strcasecmp(distro, "fedora-asahi-remix") == 0) {
    color_outer = "\033[1;31m"; // bold red
    color_inner = "\033[1;37m"; // bold white
  } else if (strcasecmp(distro, "fedora") == 0 ||
             strncasecmp(distro, "fedora-", 7) == 0) {
    color_outer = "\033[1;34m";
    color_inner = "\033[1;37m";
  } else if (strcasecmp(distro, "nixos") == 0) {
    color_outer = "\033[1;34m";
    color_inner = "\033[1;36m";
  } else if (strcasecmp(distro, "void") == 0) {
    color_outer = "\033[1;32m";
    color_inner = "\033[1;32m";
  } else if (strcasecmp(distro, "alpine") == 0) {
    color_outer = "\033[1;34m";
    color_inner = "\033[1;37m";
  } else if (strcasecmp(distro, "opensuse-tumbleweed") == 0 ||
             strcasecmp(distro, "opensuse-leap") == 0 ||
             strcasecmp(distro, "opensuse") == 0) {
    color_outer = "\033[1;32m";
    color_inner = "\033[1;37m";
  } else if (strcasecmp(distro, "macos") == 0) {
    color_outer = "\033[1;36m";
    color_inner = "\033[1;37m";
  }
}

static void get_alignment_padding(int* vertical, int* horizontal) {
  size_t max = 0;
  for (int i = 0; i < fetch_line_count; i++) {
    size_t len = visible_width(fetch_lines[i]);
    if (len > max) {
      max = len;
    }
  }

  switch (config_v_alignment) {
    default:
    case V_ALIGN_TOP:
      *vertical = 0;
      break;
    case V_ALIGN_CENTER:
      *vertical = term_rows / 2 - render_height / 2;
      break;
    case V_ALIGN_BOTTOM:
      *vertical = term_rows - (render_height);
      break;
  }

  switch (config_h_alignment) {
    default:
    case H_ALIGN_LEFT:
      *horizontal = 0;
      break;
    case H_ALIGN_CENTER:
      *horizontal = term_cols / 2 - (anim_width + GAP + max) / 2;
      break;
    case H_ALIGN_RIGHT:
      *horizontal= term_cols - (anim_width + GAP + max);
      break;
  }
}

// Run after apply_layout() at startup and on resize so scale, center and
// frame height all describe the same projection.
static void update_projection(int show_info, int rickroll, float camera_distance,
                              float *scale, float *center) {
  *scale = 37.0f * logo_height / 36.0f * size_scale;
  float face_up = 0, face_dn = 0;
  for (int i = 0; i < POINT_COUNT; i++) {
    float zc = PZ[i] + camera_distance;
    if (zc < 0.1f) continue;
    float ys = *scale * PY[i] / zc;
    if (ys > face_up) face_up = ys;
    if (-ys > face_dn) face_dn = -ys;
  }
  *center = face_up + 1.0f;
  if (config_height == 0 && !rickroll) {
    int logo_bottom = (int)(*center + face_dn) + 2;
    int info_bottom = show_info ? fetch_line_count + 2 : 0;
    int needed = logo_bottom > info_bottom ? logo_bottom : info_bottom;
    if (needed < render_height)
      render_height = needed;
  }
}

int main(int argc, char **argv) {
  set_prog_name(argc > 0 ? argv[0] : NULL);
  setlocale(LC_CTYPE, "");
  char distro[64] = "";
  const char *logo_name = NULL;
  int rotate_x = 1, rotate_y = 1, rotate_z = 0;
  float speed = 1.0f;
  int show_info = 1;
  int use_color = 1;
  int max_frames = 0;
  int benchmark = 0, frames_set = 0;
  int rickroll_mode = 0;
  float duration = 0.0f;
  const char *shading = NULL;
  const char *shading_mode = NULL;
  int box_flag = 0;
  int speed_set = 0, height_set = 0, size_set = 0, depth_set = 0;
  int rotation_set = 0;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      printf("Usage: %s [options]\n\n", prog_name);
      printf(
          "Options:\n"
          "  -l, --logo <name>         Use a logo from fastfetch by name\n"
          "                            Any logo fastfetch supports works, "
          "e.g.:\n"
          "                              gentoo, arch, nixos, debian, ubuntu,\n"
          "                              fedora, void, alpine, opensuse, "
          "manjaro,\n"
          "                              proxmox, pop, linuxmint, "
          "endeavouros...\n"
          "                            Run 'fastfetch --list-logos' to see "
          "all\n"
          "  --rotate-x                Lock rotation to X axis only\n"
          "  --rotate-y                Lock rotation to Y axis only\n"
          "  --rotate-z                Lock rotation to Z axis only\n"
          "  -s, --speed <float>       Speed multiplier (default 1.0)\n"
          "  --size <float>            Scale the logo (e.g. 2.0 for double "
          "size)\n"
          "  --depth <float>           Scale the 3D depth (default 1.0)\n"
          "  --height <n>              Override render height in rows\n"
          "  --no-info                 Just the logo, no system info\n"
          "  --no-color                Disable logo coloring\n"
          "  --frames <n>              Stop after n frames (0 = unlimited, default)\n"
          "  --duration <seconds>      Stop after 0.001 to 86400 seconds of rendering\n"
          "                            With --frames, the first limit reached wins\n"
          "  --benchmark               Measure rendering without output or sleep\n"
          "                            Built-in logo, 120x40 terminal, no config\n"
          "                            Defaults to 1000 frames unless duration is set\n"
          "  --shading-mode <mode>     ascii (.,-~:;=!*#$@, the default), or "
          "opt into\n"
          "                            sub-cell blocks: sextants (2x3) or "
          "blocks (2x2)\n"
          "  --shading-chars <str>     Custom shading ramp, supports UTF-8\n"
          "  --box                     Draw a border box around the info block\n"
          "  --nggyu                   A surprise. Try it.\n"
          "  -V, --version             Show version\n"
          "  -h, --help                Show this help\n\n"
          "Press any key or Ctrl-C to exit. Drag the logo to rotate it.\n"
          "CLI flags override config settings.\n\n"
          "Config: ~/.config/fetch/config\n"
          "  List field names to show (in order), one per line.\n"
          "  Comment out or remove fields to hide them.\n"
          "  Available fields:\n"
          "    os, host, kernel, uptime, packages, shell, display, wm,\n"
          "    displaymanager, theme, icons, font, cursor, terminal, cpu,\n"
          "    gpu, memory, swap, disk, ip, battery, powerprofile, locale,\n"
          "    colors\n\n"
          "  Separators and custom fields:\n"
          "    ---                      Blank line separator\n"
          "    custom_Label=value       Static field (e.g. custom_Pronouns=he/him)\n\n"
          "  Extra disks:\n"
          "    disk=/home               Show additional mount point\n"
          "    disk=/data               (repeat for multiple mounts)\n\n"
          "  Settings:\n"
          "    label_color=<color>      Label color (red, green, yellow, "
          "blue,\n"
          "                             magenta, cyan, white, or ANSI number)\n"
          "    logo_outer=<color>       Extruded side color (same color format)\n"
          "    logo_inner=<color>       Front/back face color (same color format)\n"
          "    separator=<char>         Title separator character\n"
          "    show_title=<0/1>         Show user@host and underline (default 1)\n"
          "    shading_mode=<mode>      ascii (default), blocks or sextants\n"
          "    shading=<str>            Shading ramp characters\n"
          "    light=<dir>              Light direction (top-left, top-right, "
          "top,\n"
          "                             left, right, front, bottom-left, "
          "bottom-right)\n"
          "    spin=<axes>              Rotation axes (x, y, z, xy, xz, yz, or xyz)\n"
          "    speed=<float>            Rotation speed\n"
          "    size=<float>             Logo scale\n"
          "    depth=<float>            Extrusion depth (0.1 to 10; auto if unset)\n"
          "    solid_edges=<0/1>        Side walls on outline cells (default 0)\n"
          "    height=<n>               Render height in rows\n"
          "    v_alignment=<position>   top (default), center, or bottom\n"
          "    h_alignment=<position>   left (default), center, or right\n"
          "    box=<0/1>                Draw a border box around the info block\n\n"
          "Logo: ~/.config/fetch/logo.txt\n"
          "  Custom ASCII/Unicode logo. Add '# distro: <name>' as the\n"
          "  first line to set the color scheme.\n");
      return 0;
    } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-V") == 0) {
      printf("%s %s \"%s\" (%s, %s)\n", prog_name, FETCH_VERSION, FETCH_CODENAME,
             FETCH_ARCH, FETCH_OS);
      return 0;
    } else if (strcmp(argv[i], "--nggyu") == 0) {
      rickroll_mode = 1;
    } else if (strcmp(argv[i], "--logo") == 0 || strcmp(argv[i], "-l") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      logo_name = argv[++i];
    } else if (strcmp(argv[i], "--rotate-x") == 0) {
      rotation_set = 1;
      rotate_x = 1;
      rotate_y = 0;
      rotate_z = 0;
    } else if (strcmp(argv[i], "--rotate-y") == 0) {
      rotation_set = 1;
      rotate_x = 0;
      rotate_y = 1;
      rotate_z = 0;
    } else if (strcmp(argv[i], "--rotate-z") == 0) {
      rotation_set = 1;
      rotate_x = 0;
      rotate_y = 0;
      rotate_z = 1;
    } else if (strcmp(argv[i], "--speed") == 0 || strcmp(argv[i], "-s") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      const char *option = argv[i];
      if (!parse_number(option, argv[++i], -1000.0f, 1000.0f, &speed))
        return 1;
      speed_set = 1;
    } else if (strcmp(argv[i], "--no-info") == 0) {
      show_info = 0;
    } else if (strcmp(argv[i], "--no-color") == 0) {
      use_color = 0;
    } else if (strcmp(argv[i], "--benchmark") == 0) {
      benchmark = 1;
    } else if (strcmp(argv[i], "--duration") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      const char *option = argv[i];
      if (!parse_number(option, argv[++i], 0.001f, 86400.0f, &duration))
        return 1;
    } else if (strcmp(argv[i], "--frames") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      const char *option = argv[i];
      if (!parse_integer(option, argv[++i], 0, INT_MAX, &max_frames))
        return 1;
      frames_set = 1;
    } else if (strcmp(argv[i], "--shading-chars") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      shading = argv[++i];
    } else if (strcmp(argv[i], "--shading-mode") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      shading_mode = argv[++i];
    } else if (strcmp(argv[i], "--height") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      const char *option = argv[i];
      if (!parse_integer(option, argv[++i], 1, MAX_HEIGHT, &config_height))
        return 1;
      height_set = 1;
    } else if (strcmp(argv[i], "--size") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      const char *option = argv[i];
      if (!parse_number(option, argv[++i], 0.5f, 5.0f, &size_scale))
        return 1;
      size_set = 1;
    } else if (strcmp(argv[i], "--depth") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "fetch: option '%s' requires an argument\n", argv[i]);
        return 1;
      }
      const char *option = argv[i];
      if (!parse_number(option, argv[++i], 0.1f, 10.0f, &config_depth))
        return 1;
      depth_set = 1;
      depth_user_set = 1;
    } else if (strcmp(argv[i], "--box") == 0) {
      box_flag = 1;
    } else {
      fprintf(stderr, "unknown option: %s\nTry 'fetch --help'\n", argv[i]);
      return 1;
    }
  }

  if (benchmark) {
    if (frames_set && max_frames == 0 && duration == 0) {
      fprintf(stderr, "fetch: --benchmark requires a positive frame count\n");
      return 1;
    }
    if (!frames_set && duration == 0) max_frames = 1000;
    show_info = 0;
  }

  int cli_height = config_height;
  float cli_size = size_scale, cli_depth = config_depth;
  config_defaults();
  if (!benchmark) load_config();
  if (height_set) config_height = cli_height;
  if (size_set) size_scale = cli_size;
  if (depth_set) config_depth = cli_depth;
  if (benchmark) {
    term_rows = 40;
    term_cols = 120;
  } else {
    get_term_size(&term_rows, &term_cols);
  }

  // Shading: CLI flags, then config, then the ascii default
  if (!shading && config_shading[0])
    shading = config_shading;
  if (!shading_mode && config_shading_mode[0])
    shading_mode = config_shading_mode;
  if (!select_shading(shading_mode, shading)) {
    fprintf(stderr, "unknown shading mode: %s\nTry 'fetch --help'\n",
            shading_mode);
    return 1;
  }
  if (!speed_set && config_speed_set)
    speed = config_speed;
  if (config_spin_x >= 0 && !rotation_set) {
    rotate_x = config_spin_x;
    rotate_y = config_spin_y;
    rotate_z = config_spin_z;
  }
  if (box_flag)
    config_box = 1;

  if (logo_name) {
    if (!load_logo_fastfetch(logo_name))
      load_default_logo();
    strncpy(distro, logo_name, sizeof(distro) - 1);
  } else if (benchmark) {
    load_default_logo();
    strcpy(distro, "gentoo");
  } else {
    // Try logo.txt first
    int has_custom_logo = load_logo_file();
    if (file_distro[0])
      strncpy(distro, file_distro, sizeof(distro) - 1);
    else
      detect_distro(distro, sizeof(distro));

    // Only try fastfetch if no custom logo.txt was loaded
    int got_logo = has_custom_logo;
    if (!got_logo && distro[0]) {
      got_logo = load_logo_fastfetch(distro);
      if (!got_logo && distro_id_like[0]) {
        char like_copy[64];
        strncpy(like_copy, distro_id_like, sizeof(like_copy) - 1);
        like_copy[sizeof(like_copy) - 1] = '\0';
        char *tok = strtok(like_copy, " ");
        while (tok && !got_logo) {
          got_logo = load_logo_fastfetch(tok);
          if (got_logo)
            strncpy(distro, tok, sizeof(distro) - 1);
          tok = strtok(NULL, " ");
        }
      }
    }
    if (!got_logo && logo_rows == 0) {
      load_default_logo();
      if (distro[0] && strcasecmp(distro, "gentoo") != 0)
        fprintf(stderr,
                "fetch: couldn't load %s logo (is fastfetch installed?). "
                "using built-in gentoo logo.\n",
                distro);
    }
  }

  // Process logo into codepoint cells
  process_logo();

  if (distro[0])
    set_distro_colors(distro);
  if (config_logo_outer[0])
    color_outer = config_logo_outer;
  if (config_logo_inner[0])
    color_inner = config_logo_inner;

  typedef void (*gather_fn)(void);
  gather_fn fns[F_COUNT] = {
      [F_OS] = gather_os,
      [F_HOST] = gather_host,
      [F_KERNEL] = gather_kernel,
      [F_UPTIME] = gather_uptime,
      [F_PACKAGES] = gather_packages,
      [F_SHELL] = gather_shell,
      [F_DISPLAY] = gather_display,
      [F_WM] = gather_wm,
      [F_DISPLAYMANAGER] = gather_displaymanager,
      [F_THEME] = gather_theme,
      [F_ICONS] = gather_icons,
      [F_FONT] = gather_font,
      [F_CURSOR] = gather_cursor,
      [F_TERMINAL] = gather_terminal,
      [F_CPU] = gather_cpu,
      [F_GPU] = gather_gpu,
      [F_MEMORY] = gather_memory,
      [F_SWAP] = gather_swap,
      [F_DISK] = gather_disk,
      [F_IP] = gather_ip,
      [F_BATTERY] = gather_battery,
      [F_POWERPROFILE] = gather_powerprofile,
      [F_LOCALE] = gather_locale,
      [F_COLORS] = NULL,
  };

  for (int i = 0; i < F_COUNT; i++)
    field_line[i] = -1;

  if (show_info) {
    if (config_show_title)
      gather_title();
    for (int i = 0; i < field_count; i++) {
      int id = field_order[i];
      if (id == F_SEPARATOR) {
        add_line("");
      } else if (id >= F_CUSTOM_BASE && id < F_CUSTOM_BASE + MAX_CUSTOM) {
        int ci = id - F_CUSTOM_BASE;
        add_info(custom_label[ci], "%s", custom_value[ci]);
      } else if (id == F_COLORS) {
        add_line("");
        add_line("\033[40m   \033[41m   \033[42m   \033[43m   "
                 "\033[44m   \033[45m   \033[46m   \033[47m   \033[0m");
        add_line("\033[100m   \033[101m   \033[102m   \033[103m   "
                 "\033[104m   \033[105m   \033[106m   \033[107m   \033[0m");
      } else if (id < F_COUNT && fns[id]) {
        current_field = id;
        fns[id]();
      }
    }
    current_field = -1;
  }
  if (config_box)
    box_wrap_lines();
  apply_layout(show_info, rickroll_mode);

  build_points();

  float A = 0.0f;
  float B = 0.0f;
  float C = 0.0f;
  float K1, fixed_y_center;
  const float K2 = 5.5f;
  update_projection(show_info, rickroll_mode, K2, &K1, &fixed_y_center);
  if (rickroll_mode)
    build_rickroll(0);

  // Pre-compute Blinn-Phong half-vector (view direction is constant (0,0,-1))
  const float hx0 = (light_x + 0.0f), hy0 = (light_y + 0.0f), hz0 = (light_z - 1.0f);
  const float hl0 = sqrtf(hx0 * hx0 + hy0 * hy0 + hz0 * hz0);
  const float hlx = hx0 / hl0, hly = hy0 / hl0, hlz = hz0 / hl0;

  if (!benchmark) {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGWINCH, handle_winch);
    atexit(cleanup);
  }

  int fetch_start = show_info ? 1 : 0;

  if (!benchmark && tcgetattr(STDIN_FILENO, &orig_termios) == 0) {
    termios_saved = 1;
    struct termios raw = orig_termios;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
  }

  if (!benchmark) {
    printf("\033[?25l\033[?1002h\033[?1006h\033[2J");
    fflush(stdout);
  }

  int mouse_dragging = 0;
  int mouse_last_x = 0, mouse_last_y = 0;
  float drag_vx = 0.0f, drag_vy = 0.0f;

  struct timespec benchmark_start, benchmark_end;
  unsigned long long rendered_frames = 0;
  unsigned long long rendered_bytes = 0;
  const char *last_frame = NULL;
  size_t last_frame_size = 0;
  if ((benchmark || duration > 0) &&
      clock_gettime(CLOCK_MONOTONIC, &benchmark_start) != 0) {
    perror("fetch: render clock");
    return 1;
  }

  for (unsigned long long frame = 0;
       max_frames == 0 || frame < (unsigned long long)max_frames; frame++) {
    if (duration > 0) {
      struct timespec now;
      if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        perror("fetch: render clock");
        return 1;
      }
      double elapsed = (double)(now.tv_sec - benchmark_start.tv_sec) +
                       (now.tv_nsec - benchmark_start.tv_nsec) / 1e9;
      if (elapsed >= duration) break;
    }
    // Read input: mouse events control rotation, any other key exits.
    // Peek one byte first — only consume input if it's an escape (mouse).
    // Non-escape bytes stay in the buffer so the shell gets the keypress.
    int should_break = 0;
    struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
    while (!benchmark && poll(&pfd, 1, 0) > 0) {
      static char ibuf[128];
      static int ibuf_len = 0;

      if (ibuf_len == 0) {
        // Check how many bytes are pending before reading.
        // Mouse escapes are at least 9 bytes (\033[<0;1;1M).
        // A single pending byte is a regular keypress — exit
        // without consuming it so the shell gets it.
        int avail = 0;
        ioctl(STDIN_FILENO, FIONREAD, &avail);
        if (avail <= 0) break;
        if (avail == 1) {
          // Almost certainly a keypress, not a mouse event.
          // Leave it in the buffer for the shell.
          should_break = 1;
          break;
        }
        int n = read(STDIN_FILENO, ibuf, avail < (int)sizeof(ibuf) ? avail : (int)sizeof(ibuf));
        if (n <= 0) { should_break = 1; break; }
        ibuf_len = n;
        if (ibuf[0] != '\033') {
          ibuf_len = 0;
          should_break = 1;
          break;
        }
      } else {
        int n = read(STDIN_FILENO, ibuf + ibuf_len, sizeof(ibuf) - ibuf_len);
        if (n <= 0) { should_break = 1; break; }
        ibuf_len += n;
      }

      int i = 0;
      while (i < ibuf_len) {
        if (ibuf[i] == '\033') {
          if (i + 2 >= ibuf_len) break;
          if (ibuf[i+1] == '[' && ibuf[i+2] == '<') {
            int j = i + 3;
            int btn = 0, mx = 0, my = 0;
            while (j < ibuf_len && ibuf[j] >= '0' && ibuf[j] <= '9')
              btn = append_escape_digit(btn, ibuf[j++]);
            if (j >= ibuf_len) break;
            if (ibuf[j] == ';') j++;
            while (j < ibuf_len && ibuf[j] >= '0' && ibuf[j] <= '9')
              mx = append_escape_digit(mx, ibuf[j++]);
            if (j >= ibuf_len) break;
            if (ibuf[j] == ';') j++;
            while (j < ibuf_len && ibuf[j] >= '0' && ibuf[j] <= '9')
              my = append_escape_digit(my, ibuf[j++]);
            if (j >= ibuf_len) break;
            char trail = ibuf[j++];
            if (trail != 'M' && trail != 'm') { i = j; continue; }

            if (btn == 0 && trail == 'M') {
              mouse_dragging = 1;
              mouse_last_x = mx;
              mouse_last_y = my;
              drag_vx = 0.0f;
              drag_vy = 0.0f;
            } else if (btn == 32 && trail == 'M' && mouse_dragging) {
              int dx = mx - mouse_last_x;
              int dy = my - mouse_last_y;
              drag_vy = -dx * 0.03f;
              drag_vx = -dy * 0.03f;
              B += drag_vy;
              A += drag_vx;
              mouse_last_x = mx;
              mouse_last_y = my;
            } else if (btn == 0 && trail == 'm') {
              mouse_dragging = 0;
            }
            i = j;
          } else {
            i++;
            while (i < ibuf_len && ibuf[i] < 0x40) i++;
            if (i < ibuf_len) i++;
          }
        } else {
          should_break = 1;
          break;
        }
      }
      if (i > 0 && i < ibuf_len) {
        memmove(ibuf, ibuf + i, ibuf_len - i);
        ibuf_len -= i;
      } else if (i >= ibuf_len) {
        ibuf_len = 0;
      }
      if (ibuf_len == (int)sizeof(ibuf))
        should_break = 1;
      if (should_break) break;
    }
    if (should_break) break;
    if (rickroll_mode)
      build_rickroll((long long)frame * 50000LL);
    // Handle terminal resize: recompute the same layout as startup
    if (term_resized) {
      term_resized = 0;
      get_term_size(&term_rows, &term_cols);
      apply_layout(show_info, rickroll_mode);
      update_projection(show_info, rickroll_mode, K2, &K1, &fixed_y_center);
      if (rickroll_mode)
        build_rickroll((long long)frame * 50000LL);
      printf("\033[2J");
      fflush(stdout);
    }
    // Refresh fast dynamic fields every ~1 second (20 frames).
    // Uptime/memory/swap/battery are pure /proc and /sys reads, no popen,
    // so they don't hitch the animation. GPU usage is sysfs too; its one
    // subprocess (nvidia-smi, ~25 ms per call on a two-board box) only runs
    // every 5th tick. Disk/ip use popen and stay static (restart to refresh).
    if (show_info && frame > 0 && frame % 20 == 0) {
      is_refresh_pass = 1;
      if (field_line[F_UPTIME] >= 0) {
        current_field = F_UPTIME;
        gather_uptime();
      }
      if (field_line[F_MEMORY] >= 0) {
        current_field = F_MEMORY;
        gather_memory();
      }
      if (field_line[F_SWAP] >= 0) {
        current_field = F_SWAP;
        gather_swap();
      }
      if (field_line[F_BATTERY] >= 0) {
        current_field = F_BATTERY;
        gather_battery();
      }
      if (field_line[F_GPU] >= 0) {
        current_field = F_GPU;
        gather_gpu();
      }
      current_field = -1;
      is_refresh_pass = 0;
    }

    clear_buf();
    if (!mouse_dragging) {
      if (drag_vx != 0.0f || drag_vy != 0.0f) {
        A += drag_vx;
        B += drag_vy;
      } else {
        A += rotate_x ? 0.04f * speed : 0.0f;
        B += rotate_y ? 0.06f * speed : 0.0f;
        C += rotate_z ? 0.05f * speed : 0.0f;
      }
    }
    float cA = cosf(A), sA = sinf(A);
    float cB = cosf(B), sB = sinf(B);
    float cC = cosf(C), sC = sinf(C);

    const float lx = light_x, ly = light_y, lz = light_z;
    const float y_center = (!layout_stacked && show_info)
                              ? fixed_y_center
                              : render_height * 0.5f;
    const int smax = shading_count - 1;
    const float half_aw = (float)anim_width * 0.5f;
    const float k1x2 = K1 * 2.0f;
    const int aw = anim_width;

    for (int i = 0; i < POINT_COUNT; i++) {
      float px = PX[i], py = PY[i], pz = PZ[i];
      float nx = NX[i], ny = NY[i], nz = NZ[i];

      float y1 = py * cA - pz * sA;
      float z1 = py * sA + pz * cA;
      float x2 = px * cB + z1 * sB;
      float z2 = -px * sB + z1 * cB;
      float y2 = y1;
      float x3 = x2 * cC - y2 * sC;
      float y3 = x2 * sC + y2 * cC; 

      float ny1 = ny * cA - nz * sA;
      float nz1 = ny * sA + nz * cA;
      float nx2 = nx * cB + nz1 * sB;
      float nz2 = -nx * sB + nz1 * cB;
      float ny2 = ny1;
      float nx3 = nx2 * cC - ny2 * sC;
      float ny3 = nx2 * sC + ny2 * cC;

      float zc = z2 + K2;
      if (zc < 0.1f)
        continue;
      float ooz = 1.0f / zc;
      int xs = (int)((half_aw + k1x2 * x3 * ooz) * sub_cols);
      int ys = (int)((y_center - K1 * y3 * ooz) * sub_rows);
      if (xs < 0 || xs >= aw * sub_cols || ys < 0 ||
          ys >= render_height * sub_rows)
        continue;

      if (ooz > zbuf[ys][xs]) {
        float diff = nx3 * lx + ny3 * ly + nz2 * lz;
        if (diff < 0)
          diff = 0;

        float spec_dot = nx3 * hlx + ny3 * hly + nz2 * hlz;
        if (spec_dot < 0)
          spec_dot = 0;
        float spec = spec_dot * spec_dot;
        spec = spec * spec;
        spec = spec * spec;

        float L = 0.08f + 0.62f * diff + 0.30f * spec;
        if (L > 1.0f)
          L = 1.0f;

        zbuf[ys][xs] = ooz;
        lumbuf[ys][xs] = L;
        colorbuf[ys][xs] = PCOLOR[i];
      }
    }

    int top_padding;
    int left_padding;
    get_alignment_padding(&top_padding, &left_padding);

    // Batch entire frame into a single write (reuse buffer across frames)
    static char *out_buf = NULL;
    static size_t out_cap = 0;
    size_t need = (render_height + stacked_info_rows + 2) * (2048u + left_padding) + 64 + top_padding;
    if (need > out_cap) {
      free(out_buf);
      out_buf = malloc(need);
      out_cap = out_buf ? need : 0;
    }
    if (!out_buf) {
      if (!benchmark) printf("\033[?25h");
      fprintf(stderr, "fetch: couldn't allocate frame buffer\n");
      return 1;
    }
    char *p = out_buf;
    char *end = out_buf + need - 8;
    *p++ = '\033'; *p++ = '[';
    *p++ = 'H';

    // Pre-formatted reset + newline sequences
    const char reset_seq[] = "\033[0m";
    const char clr_seq[] = "\033[K";

    // Pre-formatted common ANSI color escape prefix: \033[1;XXm
    // c is in 30-37 or 90-97, pre-encode the 6-byte prefix (cached across frames)
    static char ansi_tbl[128][8];
    static int ansi_len[128];
    int inner_len = strlen(color_inner);
    int outer_len = strlen(color_outer);

    if (top_padding > 0) {
      memset(p, '\n', top_padding);
      p += top_padding;
    }

    for (int i = 0; i < render_height && p + 8 < end; i++) {
      if (left_padding > 0) {
        memset(p, ' ', left_padding);
        p += left_padding;
      }

      if (!use_color) {
        for (int j = 0; j < aw && p + 8 < end; j++) {
          if (rickroll_mode) {
            char ch = (i < MAX_HEIGHT && j < anim_width) ? rick_cell[i][j] : 0;
            if (ch == 0) {
              *p++ = ' ';
              continue;
            }
            if (ch == RICK_NOTE_A || ch == RICK_NOTE_B) {
              memcpy(p, ch == RICK_NOTE_A ? "\xE2\x99\xAA" : "\xE2\x99\xAB", 3);
              p += 3;
            } else {
              *p++ = ch;
            }
            continue;
          }
          int c = 0, width;
          const char *sc = cell_glyph(i, j, smax, &c, &width);
          j += width - 1;
          if (!sc) { *p++ = ' '; continue; }
          int k = 0;
          while (k < 4 && sc[k]) { p[k] = sc[k]; k++; }
          p += k ? k : 1;
        }
      } else {
        int prev_color = -1;
        int prev_kind = -1;
        for (int j = 0; j < aw && p + 24 < end; j++) {
          if (rickroll_mode) {
            char ch = (i < MAX_HEIGHT && j < anim_width) ? rick_cell[i][j] : 0;
            if (ch == 0) {
              if (prev_kind != -1) {
                memcpy(p, reset_seq, 4);
                p += 4;
                prev_kind = -1;
              }
              *p++ = ' ';
              continue;
            }
            int kind = (i < MAX_HEIGHT && j < anim_width) ? rick_color[i][j] : 0;
            if (kind != prev_kind) {
              const char *cs = (kind == RICK_C_NOTE) ? note_color
                             : (kind == RICK_C_LYRIC) ? lyric_color
                                                      : rick_shades[kind];
              int clen = (int)strlen(cs);
              memcpy(p, cs, clen);
              p += clen;
              prev_kind = kind;
            }
            if (ch == RICK_NOTE_A || ch == RICK_NOTE_B) {
              memcpy(p, ch == RICK_NOTE_A ? "\xE2\x99\xAA" : "\xE2\x99\xAB", 3);
              p += 3;
            } else {
              *p++ = ch;
            }
            continue;
          }
          int c = 0, width;
          const char *sc = cell_glyph(i, j, smax, &c, &width);
          j += width - 1;
          if (!sc) {
            if (prev_color != -1) {
              memcpy(p, reset_seq, 4); p += 4;
              prev_color = -1;
            }
            *p++ = ' ';
          } else {
            if (c != prev_color) {
              if (logo_has_ansi && c > 0 && c < 128) {
                // Build ANSI escape lazily on first use
                if (!ansi_len[c]) {
                  ansi_len[c] = snprintf(ansi_tbl[c], sizeof(ansi_tbl[c]),
                                         "\033[1;%dm", c);
                }
                memcpy(p, ansi_tbl[c], ansi_len[c]);
                p += ansi_len[c];
              } else {
                const char *cs = (c == 1) ? color_inner : color_outer;
                int clen = (c == 1) ? inner_len : outer_len;
                memcpy(p, cs, clen); p += clen;
              }
              prev_color = c;
            }
            int k = 0;
            while (k < 4 && sc[k]) { p[k] = sc[k]; k++; }
            p += k ? k : 1;
          }
        }
        if ((prev_color != -1 || prev_kind != -1) && p + 4 < end) {
          memcpy(p, reset_seq, 4); p += 4;
        }
      }

      int fi = i - fetch_start;
      if (!layout_stacked && fi >= 0 && fi < fetch_line_count &&
          p + GAP + 4 < end) {
        memset(p, ' ', GAP); p += GAP;
        p = emit_clipped(p, end, fetch_lines[fi], info_clip_cols);
      }

      // Erase to end of line + newline
      if (p + 8 >= end) break;
      memcpy(p, clr_seq, 3); p += 3;
      *p++ = '\n';
    }
    if (layout_stacked && stacked_info_rows > 0) {
      if (render_height > 0 && p + 8 < end) {
        memcpy(p, clr_seq, 3); p += 3;
        *p++ = '\n';
      }
      for (int i = 0; i < stacked_info_rows && p + 16 < end; i++) {
        p = emit_clipped(p, end, fetch_lines[i], info_clip_cols);
        memcpy(p, clr_seq, 3); p += 3;
        *p++ = '\n';
      }
    }
    if (benchmark) {
      last_frame = out_buf;
      last_frame_size = (size_t)(p - out_buf);
      rendered_bytes += last_frame_size;
      rendered_frames++;
    } else {
      if (write(STDOUT_FILENO, out_buf, p - out_buf) < 0)
        break;
      rendered_frames++;
      if (max_frames > 0 && rendered_frames >= (unsigned long long)max_frames)
        break;
      unsigned int delay = 50000;
      if (duration > 0) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
          perror("fetch: render clock");
          return 1;
        }
        double remaining = duration - ((double)(now.tv_sec - benchmark_start.tv_sec) +
                           (now.tv_nsec - benchmark_start.tv_nsec) / 1e9);
        if (remaining <= 0) break;
        if (remaining < 0.05) delay = (unsigned int)(remaining * 1e6);
      }
      usleep(delay);
    }
  }

  if (benchmark) {
    if (clock_gettime(CLOCK_MONOTONIC, &benchmark_end) != 0) {
      perror("fetch: benchmark clock");
      return 1;
    }
    double elapsed = (double)(benchmark_end.tv_sec - benchmark_start.tv_sec) +
                     (benchmark_end.tv_nsec - benchmark_start.tv_nsec) / 1e9;
    // Consume the final frame outside the timed loop for output comparisons.
    uint32_t checksum = 2166136261u;
    for (size_t i = 0; i < last_frame_size; i++)
      checksum = (checksum ^ (unsigned char)last_frame[i]) * 16777619u;
    printf("Rendered %llu frames in %.6f seconds\n", rendered_frames, elapsed);
    printf("%.2f FPS, %.6f ms/frame\n",
           elapsed > 0 ? rendered_frames / elapsed : 0,
           rendered_frames > 0 ? elapsed * 1000 / rendered_frames : 0);
    printf("Canvas: %dx%d, points: %d, bytes: %llu, final-frame checksum: %08x\n",
           anim_width, render_height, POINT_COUNT, rendered_bytes, checksum);
    return 0;
  }

  printf("\033[?25h");
  fflush(stdout);
  return 0;
}
