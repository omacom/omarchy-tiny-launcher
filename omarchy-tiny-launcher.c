// A tiny launcher for Omarchy's Tiny: one bar laid over the status bar, where
// typing picks an app or an omarchy command, its name completes in faint text,
// and the other matches follow.
// Tab completes, Enter starts or runs it, Esc closes.
//
// Usage: omarchy-tiny-launcher
//
// Run again while it's open, it closes it, so one key both opens and closes.
//
// A plain Wayland client with no toolkit: one layer-shell surface on the
// focused monitor, text drawn with FreeType into shared memory, keys read with
// xkbcommon. It lives only while it's open. The apps are the desktop entries
// the Omarchy launcher lists, started the way it starts them.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <limits.h>
#include <math.h>
#include <pixman.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

// The Omarchy bar's measures, in logical pixels, as omarchy-tiny-status uses.
#define BAR_HEIGHT 26
#define TEXT_SIZE 12
#define LOGO_SIZE 13
#define LOGO_SLOT 27
#define LABEL_MARGIN 8.5
#define MATCH_GAP 24  // between the input and the matches, and between matches
#define HISTORY_MAX 25

#define LOGO 0xe900

#define TEXT_FONT "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Regular.ttf"
#define LOGO_FONT "/usr/share/fonts/omarchy/omarchy.ttf"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *fractional_manager;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;

static struct wl_surface *surface;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct wp_viewport *viewport;
static int surface_width;    // logical, once configured
// From wp_fractional_scale_v1, which Hyprland sends only once the surface is
// on a monitor, so the first frame is drawn at 1 and redrawn when it says.
static uint32_t scale120 = 120;
static bool running = true;

static uint32_t background = 0xff000000, foreground = 0xffffffff;

// --- Small helpers -----------------------------------------------------------

// Everything left to read from fd, as a string, closing it.
static char *read_all(int fd) {
  if (fd < 0)
    return NULL;
  size_t size = 0, cap = 4096;
  char *data = malloc(cap);
  ssize_t n = 0;
  while (data && (n = read(fd, data + size, cap - size - 1)) > 0) {
    size += n;
    if (cap - size < 1024) {
      char *bigger = realloc(data, cap *= 2);
      if (!bigger)
        free(data);
      data = bigger;
    }
  }
  close(fd);
  if (n < 0) {
    free(data);
    return NULL;
  }
  if (data)
    data[size] = '\0';
  return data;
}

static char *read_file(const char *path) {
  return read_all(open(path, O_RDONLY | O_CLOEXEC));
}

// Starts a command on its own, through a child that exits at once, so it
// outlives the launcher and is nobody's child here.
static void run(char *const argv[]) {
  pid_t child = fork();
  if (child == 0) {
    setsid();
    if (fork() == 0) {
      execvp(argv[0], argv);
      _exit(127);
    }
    _exit(0);
  }
  if (child > 0)
    waitpid(child, NULL, 0);
}

// The next character of UTF-8 text, advancing past it; U+FFFD for a bad byte.
static uint32_t next_char(const char **s) {
  const unsigned char *p = (const unsigned char *)*s;
  uint32_t c = *p++;
  int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
  if (c >= 0x80 && extra == 0) {
    *s = (const char *)p;
    return 0xfffd;
  }
  if (extra)
    c &= 0x3f >> extra;
  while (extra-- > 0 && (*p & 0xc0) == 0x80)
    c = (c << 6) | (*p++ & 0x3f);
  *s = (const char *)p;
  return c;
}

// --- Theme -------------------------------------------------------------------

static void read_colors(void) {
  const char *home = getenv("HOME");
  char path[PATH_MAX];
  snprintf(path, sizeof path, "%s/.local/state/omarchy/current/theme/colors.toml", home ? home : "");
  char *text = read_file(path);
  if (!text)
    return;
  for (char *rest, *line = strtok_r(text, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
    char key[32];
    unsigned rgb;
    if (sscanf(line, " %31[a-z_] = \"#%6x\"", key, &rgb) != 2)
      continue;
    if (strcmp(key, "background") == 0)
      background = 0xff000000u | rgb;
    else if (strcmp(key, "foreground") == 0)
      foreground = 0xff000000u | rgb;
  }
  free(text);
}

// --- Apps --------------------------------------------------------------------

// A desktop entry, read as the Omarchy launcher reads it
// (shell/services/AppLibrary.qml and desktop-entries.sh).
struct app {
  char *id;      // the desktop file id, without .desktop
  char *name;    // in the session's language when the entry has it
  char *search;  // name, generic name, keywords and id, lowercased
  char *exec;    // only for entries run in a terminal
  bool hidden;
  bool word;     // a word of an omarchy command, completed rather than run
  int score;
};

static struct app *apps;
static int app_count, app_cap;
static char lang_full[32], lang_short[16], desktops[256];

static char *lowercase(char *s) {
  for (char *p = s; *p; p++)
    if (*p >= 'A' && *p <= 'Z')
      *p += 'a' - 'A';
  return s;
}

static struct app *app_by_id(const char *id) {
  for (int i = 0; i < app_count; i++)
    if (strcmp(apps[i].id, id) == 0)
      return &apps[i];
  return NULL;
}

// Whether a ;-separated list names one of the session's desktops.
static bool names_desktop(const char *list) {
  char names[256], copy[512];
  snprintf(names, sizeof names, "%s", desktops);
  for (char *rest, *d = strtok_r(names, ":", &rest); d; d = strtok_r(NULL, ":", &rest)) {
    snprintf(copy, sizeof copy, ";%s;", list);
    char needle[80];
    snprintf(needle, sizeof needle, ";%s;", d);
    if (strstr(copy, needle))
      return true;
  }
  return false;
}

static struct app *new_app(void) {
  if (app_count == app_cap) {
    struct app *bigger = realloc(apps, (app_cap = app_cap ? app_cap * 2 : 128) * sizeof *apps);
    if (!bigger)
      return NULL;
    apps = bigger;
  }
  return &apps[app_count++];
}

static void read_entry(const char *path, const char *id) {
  if (app_by_id(id))
    return;  // an earlier directory's entry of the same id wins, hidden or not
  char *text = read_file(path);
  if (!text)
    return;
  char *name = NULL, *local_full = NULL, *local_short = NULL, *generic = NULL, *keywords = NULL, *exec = NULL;
  bool in_entry = false, application = false, hidden = false, terminal = false;
  char key_full[48], key_short[48];
  snprintf(key_full, sizeof key_full, "Name[%s]", lang_full);
  snprintf(key_short, sizeof key_short, "Name[%s]", lang_short);
  for (char *rest, *line = strtok_r(text, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
    line[strcspn(line, "\r")] = '\0';
    if (line[0] == '[') {
      in_entry = strcmp(line, "[Desktop Entry]") == 0;
      continue;
    }
    char *eq = strchr(line, '=');
    if (!in_entry || !eq)
      continue;
    *eq = '\0';
    char *key = line, *value = eq + 1;
    if (strcmp(key, "Type") == 0)
      application = strcmp(value, "Application") == 0;
    else if (strcmp(key, "Name") == 0)
      name = value;
    else if (lang_full[0] && strcmp(key, key_full) == 0)
      local_full = value;
    else if (lang_short[0] && strcmp(key, key_short) == 0)
      local_short = value;
    else if (strcmp(key, "GenericName") == 0)
      generic = value;
    else if (strcmp(key, "Keywords") == 0)
      keywords = value;
    else if (strcmp(key, "Exec") == 0)
      exec = value;
    else if (strcmp(key, "Terminal") == 0)
      terminal = strcmp(value, "true") == 0;
    else if ((strcmp(key, "NoDisplay") == 0 || strcmp(key, "Hidden") == 0) && strcmp(value, "true") == 0)
      hidden = true;
    else if (strcmp(key, "OnlyShowIn") == 0 && !names_desktop(value))
      hidden = true;
    else if (strcmp(key, "NotShowIn") == 0 && names_desktop(value))
      hidden = true;
  }
  if (local_full)
    name = local_full;
  else if (local_short)
    name = local_short;

  struct app *a = new_app();
  if (!a) {
    free(text);
    return;
  }
  *a = (struct app){.id = strdup(id), .hidden = hidden || !application || !name || !name[0] || !exec};
  if (!a->hidden) {
    a->name = strdup(name);
    if (asprintf(&a->search, "%s %s %s %s", name, generic ? generic : "", keywords ? keywords : "", id) < 0)
      a->search = NULL;
    else
      lowercase(a->search);
    if (terminal)
      a->exec = strdup(exec);
    if (!a->id || !a->name || !a->search)
      a->hidden = true;
  }
  free(text);
}

// Every .desktop file under dir, with the id the spec gives it: the path below
// applications/, slashes made dashes.
static void read_entries(const char *dir, const char *prefix) {
  DIR *d = opendir(dir);
  if (!d)
    return;
  struct dirent **names;
  int count = scandir(dir, &names, NULL, alphasort);
  closedir(d);
  for (int i = 0; i < count; i++) {
    const char *n = names[i]->d_name;
    char path[PATH_MAX], id[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, n);
    size_t length = strlen(n);
    if (n[0] == '.') {
      // skip . and .. and dotfiles
    } else if (names[i]->d_type == DT_DIR) {
      snprintf(id, sizeof id, "%s%s-", prefix, n);
      read_entries(path, id);
    } else if (length > 8 && strcmp(n + length - 8, ".desktop") == 0) {
      snprintf(id, sizeof id, "%s%.*s", prefix, (int)(length - 8), n);
      read_entry(path, id);
    }
    free(names[i]);
  }
  free(names);
}

static void read_apps(void) {
  const char *locale = getenv("LC_ALL");
  if (!locale || !locale[0])
    locale = getenv("LC_MESSAGES");
  if (!locale || !locale[0])
    locale = getenv("LANG");
  if (locale && strcmp(locale, "C") != 0 && strcmp(locale, "POSIX") != 0) {
    snprintf(lang_full, sizeof lang_full, "%.*s", (int)strcspn(locale, ".@"), locale);
    snprintf(lang_short, sizeof lang_short, "%.*s", (int)strcspn(locale, "_.@"), locale);
  }
  const char *names[] = {getenv("XDG_CURRENT_DESKTOP"), getenv("XDG_SESSION_DESKTOP"), getenv("DESKTOP_SESSION")};
  for (int i = 0; i < 3; i++)
    if (names[i] && names[i][0])
      snprintf(desktops + strlen(desktops), sizeof desktops - strlen(desktops), "%s%s", desktops[0] ? ":" : "", names[i]);

  const char *home = getenv("HOME"), *data_home = getenv("XDG_DATA_HOME"), *data_dirs = getenv("XDG_DATA_DIRS");
  char dir[PATH_MAX];
  if (data_home && data_home[0])
    snprintf(dir, sizeof dir, "%s/applications", data_home);
  else
    snprintf(dir, sizeof dir, "%s/.local/share/applications", home ? home : "");
  read_entries(dir, "");
  char *dirs = strdup(data_dirs && data_dirs[0] ? data_dirs : "/usr/local/share:/usr/share");
  for (char *rest, *d = dirs ? strtok_r(dirs, ":", &rest) : NULL; d; d = strtok_r(NULL, ":", &rest)) {
    snprintf(dir, sizeof dir, "%s/applications", d);
    read_entries(dir, "");
  }
  free(dirs);

  // The ids Omarchy keeps out of its launcher.
  const char *omarchy = getenv("OMARCHY_PATH");
  if (omarchy) {
    snprintf(dir, sizeof dir, "%s/default/omarchy/launcher.hides", omarchy);
    char *text = read_file(dir);
    for (char *rest, *line = text ? strtok_r(text, "\n", &rest) : NULL; line; line = strtok_r(NULL, "\n", &rest)) {
      size_t length = strlen(line);
      if (length > 8 && strcmp(line + length - 8, ".desktop") == 0)
        line[length - 8] = '\0';
      struct app *a = app_by_id(line);
      if (a)
        a->hidden = true;
    }
    free(text);
  }
}

// --- Matching ----------------------------------------------------------------

static char query[256];
static struct app **matches;
static int match_cap, match_count, selected, first_shown, last_shown;
// Where the word being completed starts in the query: its last word in a
// command, the whole query for an app.
static char *completing = query;
static bool command;  // the query is an omarchy command: a top word, a space
static bool stepped;  // the selection was moved with the arrows or Shift+Tab

// Whether Enter takes the selected match. In a command, only one the word
// being typed begins or that was stepped to: with nothing typed, Enter runs
// the command as it stands (`system tiny`, not its first offer, on).
static bool picking(void) {
  return match_count && (!command || *completing || stepped);
}

// --- Omarchy commands --------------------------------------------------------

// What Tab offers after some words of an omarchy command line, as the
// terminal offers it: omarchy-cmd-complete runs the same completion. Two lists
// are kept, the top words (theme, system, ...) and those after the words
// typed so far, asked again only when those words change.
struct words {
  char context[sizeof query];
  bool loaded;
  struct app *list;
  int count;
};
static struct words top, after;

// The candidates for the word after context's words, one per line.
static void load_words(struct words *w, const char *context) {
  if (w->loaded && strcmp(w->context, context) == 0)
    return;
  for (int i = 0; i < w->count; i++) {
    free(w->list[i].name);
    free(w->list[i].search);
  }
  free(w->list);
  *w = (struct words){.loaded = true};
  snprintf(w->context, sizeof w->context, "%s", context);

  char copy[sizeof query], *argv[64] = {"omarchy-cmd-complete"};
  int argc = 1;
  snprintf(copy, sizeof copy, "%s", context);
  for (char *rest, *word = strtok_r(copy, " ", &rest); word && argc < 62; word = strtok_r(NULL, " ", &rest))
    argv[argc++] = word;
  argv[argc++] = "";
  argv[argc] = NULL;

  int out[2];
  if (pipe2(out, O_CLOEXEC) < 0)
    return;
  pid_t child = fork();
  if (child == 0) {
    dup2(out[1], STDOUT_FILENO);
    int null = open("/dev/null", O_RDWR);
    dup2(null, STDERR_FILENO);
    dup2(null, STDIN_FILENO);
    execvp(argv[0], argv);
    _exit(127);
  }
  close(out[1]);
  char *text = NULL;
  if (child > 0) {
    text = read_all(out[0]);
    waitpid(child, NULL, 0);
  } else {
    close(out[0]);
  }
  int lines = 0;
  for (char *p = text; p && *p; p++)
    lines += *p == '\n';
  w->list = calloc(lines + 1, sizeof *w->list);
  for (char *rest, *line = w->list && text ? strtok_r(text, "\n", &rest) : NULL; line; line = strtok_r(NULL, "\n", &rest)) {
    struct app *a = &w->list[w->count];
    *a = (struct app){.name = strdup(line), .search = strdup(line), .word = true};
    if (a->name && a->search) {
      lowercase(a->search);
      w->count++;
    }
  }
  free(text);
}

static bool is_top_word(const char *word, size_t length) {
  for (int i = 0; i < top.count; i++)
    if (strlen(top.list[i].name) == length && strncmp(top.list[i].name, word, length) == 0)
      return true;
  return false;
}

// --- Matching ----------------------------------------------------------------

// How well an app answers the query: every word of it must be in the app's
// search text, and the name beginning with the whole query ranks first, then a
// word of the name beginning with it, then the name holding it anywhere.
static int score(const struct app *a, const char *q) {
  char terms[sizeof query];
  snprintf(terms, sizeof terms, "%s", q);
  for (char *rest, *t = strtok_r(terms, " ", &rest); t; t = strtok_r(NULL, " ", &rest))
    if (!strstr(a->search, t))
      return -1;
  size_t length = strlen(q), name_length = strlen(a->name);
  if (strncasecmp(a->name, q, length) == 0)
    return 4000 - (int)name_length;
  for (const char *p = a->name; *p; p++)
    if ((*p == ' ' || *p == '-' || *p == '.') && strncasecmp(p + 1, q, length) == 0)
      return 3000 - (int)name_length;
  if (strcasestr(a->name, q))
    return 2000 - (int)name_length;
  return 1000 - (int)name_length;
}

static int compare_matches(const void *x, const void *y) {
  const struct app *a = *(struct app *const *)x, *b = *(struct app *const *)y;
  if (a->score != b->score)
    return b->score - a->score;
  return strcasecmp(a->name, b->name);
}

static void add_match(struct app *a) {
  if (match_count == match_cap) {
    struct app **bigger = realloc(matches, (match_cap = match_cap ? match_cap * 2 : 256) * sizeof *matches);
    if (!bigger)
      return;
    matches = bigger;
  }
  matches[match_count++] = a;
}

static void find_matches(void) {
  match_count = selected = first_shown = 0;
  stepped = false;
  command = false;
  completing = query;
  // Nothing typed, nothing listed: the bar starts empty.
  if (!query[0] || query[0] == ' ')
    return;

  load_words(&top, "");
  char *space = strrchr(query, ' ');
  if (space && is_top_word(query, strcspn(query, " "))) {
    // An omarchy command: complete its last word from what Tab offers after
    // the words before it, in the order it offers them.
    command = true;
    completing = space + 1;
    char context[sizeof query];
    snprintf(context, sizeof context, "%.*s", (int)(space - query), query);
    load_words(&after, context);
    size_t length = strlen(completing);
    for (int i = 0; i < after.count; i++) {
      if (strncasecmp(after.list[i].name, completing, length) == 0) {
        after.list[i].score = -i;
        add_match(&after.list[i]);
      }
    }
  } else {
    char q[sizeof query];
    snprintf(q, sizeof q, "%s", query);
    lowercase(q);
    for (int i = 0; i < app_count; i++) {
      if (!apps[i].hidden && (apps[i].score = score(&apps[i], q)) >= 0)
        add_match(&apps[i]);
    }
    // The top words of omarchy commands, by how they begin.
    for (int i = 0; !space && i < top.count; i++) {
      if (strncmp(top.list[i].search, q, strlen(q)) == 0) {
        top.list[i].score = 4000 - (int)strlen(top.list[i].name);
        add_match(&top.list[i]);
      }
    }
  }
  qsort(matches, match_count, sizeof *matches, compare_matches);
}

// Puts the selected match in place of the word being completed, and a space
// after a command word so the next word's candidates show.
static void complete(bool space) {
  if (!match_count)
    return;
  struct app *pick = matches[selected];
  size_t at = completing - query;
  snprintf(completing, sizeof query - at, "%s%s", pick->name, space && pick->word ? " " : "");
  find_matches();
}

// Runs what's typed as an omarchy command, opening a terminal only if it
// writes output, asks for input, or fails.
static void run_command(void) {
  char line[sizeof query + 128];
  snprintf(line, sizeof line,
           "if command -v omarchy-cmd-run >/dev/null; then set -- omarchy-cmd-run --; else set --; fi; exec \"$@\" omarchy %s",
           query);
  run((char *[]){"sh", "-c", line, NULL});
}

static void launch(const struct app *a) {
  if (a->exec) {
    // A terminal app goes through Omarchy's TUI launcher, as from the Omarchy
    // launcher, with the field codes left for a launcher dropped.
    char command[4096] = "exec omarchy-launch-tui";
    size_t n = strlen(command);
    command[n++] = ' ';
    for (const char *p = a->exec; *p && n < sizeof command - 1; p++) {
      if (*p == '%' && p[1]) {
        if (p[1] == '%')
          command[n++] = '%';
        p++;
      } else {
        command[n++] = *p;
      }
    }
    command[n] = '\0';
    run((char *[]){"sh", "-c", command, NULL});
  } else {
    // gtk-launch reads the entry, inside a scope under app-graphical.slice.
    char id[PATH_MAX];
    snprintf(id, sizeof id, "%s.desktop", a->id);
    run((char *[]){"uwsm-app", "--", "gtk-launch", "--", id, NULL});
  }
}

// --- Drawing -----------------------------------------------------------------

static FT_Library freetype;
static FT_Face text_face, logo_face;

struct glyph {
  pixman_image_t *pix;  // NULL for a glyph with no ink, like a space
  int x, y, width, height, advance;
};

static bool render(FT_Face face, int size, uint32_t cp, struct glyph *g) {
  *g = (struct glyph){0};
  if (!face || FT_Set_Pixel_Sizes(face, 0, size) || FT_Load_Char(face, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT))
    return false;
  FT_GlyphSlot slot = face->glyph;
  FT_Bitmap *b = &slot->bitmap;
  *g = (struct glyph){NULL, slot->bitmap_left, slot->bitmap_top, b->width, b->rows, slot->advance.x >> 6};
  if (b->pixel_mode != FT_PIXEL_MODE_GRAY || b->width == 0 || b->rows == 0)
    return true;
  int stride = (b->width + 3) & ~3;
  g->pix = pixman_image_create_bits(PIXMAN_a8, b->width, b->rows, NULL, stride);
  if (g->pix) {
    uint8_t *data = (uint8_t *)pixman_image_get_data(g->pix);
    for (unsigned row = 0; row < b->rows; row++)
      memcpy(data + row * stride, b->buffer + row * b->pitch, b->width);
  }
  return true;
}

static pixman_color_t pixman_color(uint32_t argb, double opacity) {
  double a = ((argb >> 24) & 0xff) / 255.0 * opacity;
  return (pixman_color_t){
      .red = (uint16_t)(((argb >> 16) & 0xff) * 257 * a),
      .green = (uint16_t)(((argb >> 8) & 0xff) * 257 * a),
      .blue = (uint16_t)((argb & 0xff) * 257 * a),
      .alpha = (uint16_t)(0xffff * a),
  };
}

static void draw_glyph(pixman_image_t *dst, pixman_image_t *color, struct glyph *g, int x, int baseline) {
  if (!g->pix)
    return;
  pixman_image_composite32(PIXMAN_OP_OVER, color, g->pix, dst, 0, 0, 0, 0, x + g->x, baseline - g->y, g->width, g->height);
  pixman_image_unref(g->pix);
  g->pix = NULL;
}

// Draws UTF-8 text from x, or only measures it with no dst; returns the x it
// ends at.
static int draw_text(pixman_image_t *dst, pixman_image_t *color, int size, const char *text, int x, int baseline) {
  struct glyph g;
  while (*text) {
    if (render(text_face, size, next_char(&text), &g)) {
      if (dst)
        draw_glyph(dst, color, &g, x, baseline);
      else if (g.pix)
        pixman_image_unref(g.pix);
      x += g.advance;
    }
  }
  return x;
}

static void buffer_release(void *data, struct wl_buffer *buffer) {
  wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = {buffer_release};

static void draw(void) {
  if (!layer_surface || surface_width <= 0)
    return;
  double s = scale120 / 120.0;
  int width = (int)lround(surface_width * s), height = (int)lround(BAR_HEIGHT * s), stride = width * 4;
  size_t size = (size_t)stride * height;
  int text_size = (int)lround(TEXT_SIZE * s), gap = (int)lround(MATCH_GAP * s);

  int fd = memfd_create("omarchy-tiny-launcher", MFD_CLOEXEC);
  if (fd < 0)
    return;
  uint32_t *pixels = ftruncate(fd, size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
  if (pixels == MAP_FAILED) {
    close(fd);
    return;
  }

  pixman_image_t *dst = pixman_image_create_bits(PIXMAN_a8r8g8b8, width, height, pixels, stride);
  pixman_color_t fill = pixman_color(background, 1);
  pixman_image_fill_rectangles(PIXMAN_OP_SRC, dst, &fill, 1, &(pixman_rectangle16_t){0, 0, width, height});
  pixman_color_t full = pixman_color(foreground, 1), half = pixman_color(foreground, 0.5);
  pixman_image_t *ink = pixman_image_create_solid_fill(&full), *faint = pixman_image_create_solid_fill(&half);

  struct glyph zero;
  int baseline = render(text_face, text_size, '0', &zero) ? (height + zero.y) / 2 : height * 3 / 4;
  if (zero.pix)
    pixman_image_unref(zero.pix);

  // The logo where the status bar has it, so the bar seems to become the prompt.
  int slot = (int)lround(LOGO_SLOT * s);
  struct glyph logo;
  if (render(logo_face, (int)lround(LOGO_SIZE * s), LOGO, &logo))
    draw_glyph(dst, ink, &logo, (slot - logo.width) / 2 - logo.x, (height - logo.height) / 2 + logo.y);

  // What's typed, the caret, and the rest of the selected match when it begins
  // with the word being completed.
  int x = draw_text(dst, ink, text_size, query, slot + (int)lround(2 * s), baseline);
  struct app *pick = match_count ? matches[selected] : NULL;
  size_t typed = strlen(completing);
  int caret_top = baseline - zero.height - (int)lround(2 * s), caret_height = zero.height + (int)lround(4 * s);
  pixman_image_fill_rectangles(PIXMAN_OP_SRC, dst, &full, 1, &(pixman_rectangle16_t){x, caret_top, (int)fmax(1, lround(s)), caret_height});
  if (pick && typed && strncasecmp(pick->name, completing, typed) == 0)
    x = draw_text(dst, faint, text_size, pick->name + typed, x + (int)fmax(1, lround(s)), baseline);

  // How many match, on the right when any do beyond what's typed, then as
  // many matches as fit between, leaving out the one typed out in full (as Tab
  // leaves it), which the typing already shows.
  char count[32] = "";
  if (match_count > 1 || (match_count && strcasecmp(matches[0]->name, completing) != 0))
    snprintf(count, sizeof count, "%d/%d", selected + 1, match_count);
  int right = width - (int)lround(LABEL_MARGIN * s);
  int count_x = right - draw_text(NULL, NULL, text_size, count, 0, 0);
  draw_text(dst, faint, text_size, count, count_x, baseline);

  // The list turns a page when the selection steps past its ends, and a new
  // query starts it over.
  if (selected < first_shown || selected > last_shown)
    first_shown = selected;
  last_shown = first_shown - 1;
  x += gap;
  for (int i = first_shown; i < match_count; i++) {
    const char *name = matches[i]->name;
    if (strcasecmp(name, completing) == 0) {
      last_shown = i;
      continue;
    }
    int end = draw_text(NULL, NULL, text_size, name, x, 0);
    if (end > count_x - gap)
      break;
    bool chosen = i == selected && picking();
    draw_text(dst, chosen ? ink : faint, text_size, name, x, baseline);
    if (chosen)
      pixman_image_fill_rectangles(PIXMAN_OP_SRC, dst, &full, 1, &(pixman_rectangle16_t){x, height - (int)lround(4 * s), end - x, (int)fmax(1, lround(s))});
    last_shown = i;
    x = end + gap;
  }

  pixman_image_unref(ink);
  pixman_image_unref(faint);
  pixman_image_unref(dst);
  munmap(pixels, size);

  struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
  struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  wl_buffer_add_listener(buffer, &buffer_listener, NULL);
  wl_surface_attach(surface, buffer, 0, 0);
  wl_surface_damage_buffer(surface, 0, 0, INT32_MAX, INT32_MAX);
  wp_viewport_set_destination(viewport, surface_width, BAR_HEIGHT);
  wl_surface_commit(surface);
}

// --- History -----------------------------------------------------------------

// The last 25 launches (most recent first), kept under XDG_STATE_HOME so Up
// and Down recall them across openings. Apps also save their desktop id so
// two entries sharing a display name stay distinct and recall the exact app.
struct history_entry {
  char text[sizeof query];
  char app_id[256];
};
static struct history_entry history[HISTORY_MAX];
static int history_count;
static int history_index = -1;  // -1 when editing live input
static char history_draft[sizeof query];

static void mkdir_p(const char *path, mode_t mode) {
  char buf[PATH_MAX];
  snprintf(buf, sizeof buf, "%s", path);
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(buf, mode);
      *p = '/';
    }
  }
  mkdir(buf, mode);
}

static bool history_path(char *out, size_t size, bool create_dirs) {
  const char *state = getenv("XDG_STATE_HOME");
  char dir[PATH_MAX];
  if (state && state[0]) {
    snprintf(dir, sizeof dir, "%s/omarchy", state);
  } else {
    const char *home = getenv("HOME");
    if (!home || !home[0])
      return false;
    snprintf(dir, sizeof dir, "%s/.local/state/omarchy", home);
  }
  if (create_dirs)
    mkdir_p(dir, 0755);
  snprintf(out, size, "%s/tiny-launcher-history", dir);
  return true;
}

static void read_history(void) {
  char path[PATH_MAX];
  if (!history_path(path, sizeof path, false))
    return;
  char *text = read_file(path);
  if (!text)
    return;
  for (char *rest, *line = strtok_r(text, "\n", &rest); line && history_count < HISTORY_MAX; line = strtok_r(NULL, "\n", &rest)) {
    line[strcspn(line, "\r")] = '\0';
    if (!line[0])
      continue;
    struct history_entry *e = &history[history_count];
    *e = (struct history_entry){0};
    if (strncmp(line, "a\t", 2) == 0) {
      char *id = line + 2;
      char *name = strchr(id, '\t');
      if (!name || !name[1])
        continue;
      *name++ = '\0';
      snprintf(e->app_id, sizeof e->app_id, "%s", id);
      snprintf(e->text, sizeof e->text, "%s", name);
    } else if (strncmp(line, "c\t", 2) == 0) {
      if (!line[2])
        continue;
      snprintf(e->text, sizeof e->text, "%s", line + 2);
    } else {
      snprintf(e->text, sizeof e->text, "%s", line);
    }
    history_count++;
  }
  free(text);
}

static void record_history(const char *raw, const char *app_id) {
  if (!raw)
    return;
  struct history_entry entry = {0};
  snprintf(entry.text, sizeof entry.text, "%s", raw);
  size_t len = strlen(entry.text);
  while (len > 0 && entry.text[len - 1] == ' ')
    entry.text[--len] = '\0';
  if (!entry.text[0])
    return;
  if (app_id && app_id[0])
    snprintf(entry.app_id, sizeof entry.app_id, "%s", app_id);

  // Move an existing identical entry to the front instead of duplicating it.
  int existing = -1;
  for (int i = 0; i < history_count; i++) {
    if (strcmp(history[i].app_id, entry.app_id) == 0 && strcmp(history[i].text, entry.text) == 0) {
      existing = i;
      break;
    }
  }
  int move_count = existing >= 0 ? existing : (history_count < HISTORY_MAX ? history_count : HISTORY_MAX - 1);
  for (int i = move_count; i > 0; i--)
    history[i] = history[i - 1];
  history[0] = entry;
  if (existing < 0 && history_count < HISTORY_MAX)
    history_count++;

  char path[PATH_MAX], tmp[PATH_MAX];
  if (!history_path(path, sizeof path, true))
    return;
  snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0)
    return;
  FILE *f = fdopen(fd, "w");
  if (!f) {
    close(fd);
    unlink(tmp);
    return;
  }
  for (int i = 0; i < history_count; i++) {
    if (history[i].app_id[0])
      fprintf(f, "a\t%s\t%s\n", history[i].app_id, history[i].text);
    else
      fprintf(f, "c\t%s\n", history[i].text);
  }
  if (fclose(f) == 0)
    rename(tmp, path);
  else
    unlink(tmp);
}

static void apply_history_entry(const struct history_entry *e) {
  snprintf(query, sizeof query, "%s", e->text);
  find_matches();
  if (e->app_id[0]) {
    for (int i = 0; i < match_count; i++) {
      if (!matches[i]->word && matches[i]->id && strcmp(matches[i]->id, e->app_id) == 0) {
        selected = i;
        if (i > 0)
          stepped = true;
        break;
      }
    }
  }
  draw();
}

static void step_history(bool older) {
  if (!history_count)
    return;
  if (history_index < 0)
    snprintf(history_draft, sizeof history_draft, "%s", query);
  size_t prefix = strlen(history_draft);

  if (older) {
    for (int i = history_index + 1; i < history_count; i++) {
      if (!prefix || strncasecmp(history[i].text, history_draft, prefix) == 0) {
        history_index = i;
        apply_history_entry(&history[i]);
        return;
      }
    }
  } else if (history_index >= 0) {
    for (int i = history_index - 1; i >= 0; i--) {
      if (!prefix || strncasecmp(history[i].text, history_draft, prefix) == 0) {
        history_index = i;
        apply_history_entry(&history[i]);
        return;
      }
    }
    history_index = -1;
    snprintf(query, sizeof query, "%s", history_draft);
    find_matches();
    draw();
  }
}

// --- Keys --------------------------------------------------------------------

static struct xkb_context *xkb;
static struct xkb_keymap *keymap;
static struct xkb_state *xkb_state;
static int repeat_fd = -1, repeat_rate = 25, repeat_delay = 600;
static uint32_t repeat_key;

static void delete_char(void) {
  size_t n = strlen(query);
  while (n > 0 && (query[--n] & 0xc0) == 0x80)
    ;
  query[n] = '\0';
}

static void delete_word(void) {
  size_t n = strlen(query);
  while (n > 0 && query[n - 1] == ' ')
    n--;
  while (n > 0 && query[n - 1] != ' ')
    n--;
  query[n] = '\0';
}

static void press(uint32_t key) {
  xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state, key);
  bool ctrl = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
  bool shift = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
  bool changed = false;

  switch (sym) {
  case XKB_KEY_Escape:
    running = false;
    return;
  case XKB_KEY_Return:
  case XKB_KEY_KP_Enter:
    // An omarchy command runs as typed, its last word completed; an app starts.
    if (command || (match_count && matches[selected]->word)) {
      if (picking())
        complete(false);
      record_history(query, NULL);
      run_command();
    } else if (match_count) {
      record_history(matches[selected]->name, matches[selected]->id);
      launch(matches[selected]);
    } else {
      return;
    }
    running = false;
    return;
  case XKB_KEY_Up:
    step_history(true);
    return;
  case XKB_KEY_Down:
    step_history(false);
    return;
  case XKB_KEY_Tab:
    if (!shift) {
      history_index = -1;
      complete(true);
      draw();
      return;
    }
    // fall through: Shift+Tab steps back
  case XKB_KEY_ISO_Left_Tab:
  case XKB_KEY_Right:
  case XKB_KEY_Left:
    if (match_count) {
      bool back = sym == XKB_KEY_Left || sym == XKB_KEY_ISO_Left_Tab || (sym == XKB_KEY_Tab && shift);
      // The first step only shows the selection when none was showing.
      if (picking())
        selected = (selected + (back ? match_count - 1 : 1)) % match_count;
      stepped = true;
      draw();
    }
    return;
  case XKB_KEY_BackSpace:
    if (ctrl)
      delete_word();
    else
      delete_char();
    changed = true;
    break;
  default:
    if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
      query[0] = '\0';
      changed = true;
    } else if (ctrl && (sym == XKB_KEY_w || sym == XKB_KEY_W)) {
      delete_word();
      changed = true;
    } else if (!ctrl) {
      char text[16];
      int n = xkb_state_key_get_utf8(xkb_state, key, text, sizeof text);
      size_t length = strlen(query);
      if (n > 0 && (unsigned char)text[0] >= 0x20 && text[0] != 0x7f && length + n < sizeof query) {
        memcpy(query + length, text, n + 1);
        changed = true;
      }
    }
  }
  if (changed) {
    history_index = -1;
    find_matches();
    draw();
  }
}

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }
  char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED)
    return;
  struct xkb_keymap *next = xkb_keymap_new_from_string(xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map, size);
  if (!next)
    return;
  xkb_state_unref(xkb_state);
  xkb_keymap_unref(keymap);
  keymap = next;
  xkb_state = xkb_state_new(keymap);
}

static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {}

// Focus taken away, by a click elsewhere or another window: close, as the
// Omarchy launcher does.
static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
  running = false;
}

static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
  if (!xkb_state)
    return;
  key += 8;  // evdev to xkb
  if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
    press(key);
    if (running && repeat_rate > 0 && xkb_keymap_key_repeats(keymap, key)) {
      repeat_key = key;
      struct itimerspec spec = {
          .it_value = {repeat_delay / 1000, repeat_delay % 1000 * 1000000L},
          .it_interval = {0, 1000000000L / repeat_rate},
      };
      timerfd_settime(repeat_fd, 0, &spec, NULL);
    }
  } else if (key == repeat_key) {
    repeat_key = 0;
    timerfd_settime(repeat_fd, 0, &(struct itimerspec){0}, NULL);
  }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
  if (xkb_state)
    xkb_state_update_mask(xkb_state, depressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay) {
  repeat_rate = rate;
  repeat_delay = delay;
}

// The seat is bound at version 4, whose keyboard sends only these events.
static const struct wl_keyboard_listener keyboard_listener = {keyboard_keymap, keyboard_enter, keyboard_leave, keyboard_key, keyboard_modifiers, keyboard_repeat_info};

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t caps) {
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
    keyboard = wl_seat_get_keyboard(s);
    wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
  }
}
static void seat_name(void *data, struct wl_seat *s, const char *name) {}

static const struct wl_seat_listener seat_listener = {seat_capabilities, seat_name};

// --- Wayland -----------------------------------------------------------------

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t width, uint32_t height) {
  zwlr_layer_surface_v1_ack_configure(l, serial);
  surface_width = width;
  draw();
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *l) {
  running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *f, uint32_t scale) {
  if (scale120 != scale) {
    scale120 = scale;
    draw();
  }
}

static const struct wp_fractional_scale_v1_listener fractional_listener = {preferred_scale};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
  if (strcmp(interface, wl_compositor_interface.name) == 0 && version >= 4)
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
  else if (strcmp(interface, wl_shm_interface.name) == 0)
    shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
    layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1);
  else if (strcmp(interface, wp_viewporter_interface.name) == 0)
    viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
  else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0)
    fractional_manager = wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1);
  else if (strcmp(interface, wl_seat_interface.name) == 0 && version >= 4 && !seat) {
    seat = wl_registry_bind(registry, name, &wl_seat_interface, 4);
    wl_seat_add_listener(seat, &seat_listener, NULL);
  }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {registry_global, registry_global_remove};

// Holds an abstract socket named for the user while open. A second launcher
// finds it taken, connects to say close, and goes; returns -1 then.
static int claim_instance(void) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  int length = snprintf(addr.sun_path + 1, sizeof addr.sun_path - 1, "omarchy-tiny-launcher-%u", getuid()) + 1;
  socklen_t size = offsetof(struct sockaddr_un, sun_path) + length;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -2;  // no lock to be had: open anyway
  if (bind(fd, (struct sockaddr *)&addr, size) == 0 && listen(fd, 1) == 0)
    return fd;
  connect(fd, (struct sockaddr *)&addr, size);
  close(fd);
  return -1;
}

int main(void) {
  int instance = claim_instance();
  if (instance == -1)
    return 0;

  if (FT_Init_FreeType(&freetype) || FT_New_Face(freetype, TEXT_FONT, 0, &text_face)) {
    fprintf(stderr, "Can't open %s\n", TEXT_FONT);
    return 1;
  }
  if (FT_New_Face(freetype, LOGO_FONT, 0, &logo_face))
    logo_face = NULL;
  read_colors();
  read_apps();
  read_history();
  find_matches();

  xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  display = wl_display_connect(NULL);
  if (!display || !xkb) {
    fprintf(stderr, "No Wayland display\n");
    return 1;
  }
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (!compositor || !shm || !layer_shell || !viewporter || !fractional_manager || !seat) {
    fprintf(stderr, "The compositor lacks layer shell, viewporter, fractional scale or a seat\n");
    return 1;
  }

  // One bar over the status bar on the focused monitor (no output named), on
  // top of everything and taking the keyboard while it's open.
  surface = wl_compositor_create_surface(compositor);
  viewport = wp_viewporter_get_viewport(viewporter, surface);
  struct wp_fractional_scale_v1 *fractional = wp_fractional_scale_manager_v1_get_fractional_scale(fractional_manager, surface);
  wp_fractional_scale_v1_add_listener(fractional, &fractional_listener, NULL);
  layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "omarchy-tiny-launcher");
  zwlr_layer_surface_v1_set_anchor(layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_size(layer_surface, 0, BAR_HEIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, 1);
  zwlr_layer_surface_v1_add_listener(layer_surface, &layer_listener, NULL);
  wl_surface_commit(surface);

  struct pollfd fds[3] = {
      {.fd = wl_display_get_fd(display), .events = POLLIN},
      {.fd = repeat_fd, .events = POLLIN},
      {.fd = instance, .events = POLLIN},  // a negative fd is skipped
  };
  while (running) {
    if (wl_display_dispatch_pending(display) < 0)
      break;
    if (wl_display_prepare_read(display) != 0)
      continue;
    fds[0].events = POLLIN;
    if (wl_display_flush(display) < 0) {
      if (errno != EAGAIN) {
        wl_display_cancel_read(display);
        break;
      }
      fds[0].events |= POLLOUT;
    }
    if (poll(fds, 3, -1) < 0) {
      wl_display_cancel_read(display);
      if (errno == EINTR)
        continue;
      break;
    }
    if (fds[0].revents & POLLIN) {
      if (wl_display_read_events(display) < 0)
        break;
    } else {
      wl_display_cancel_read(display);
    }
    if (fds[0].revents & (POLLERR | POLLHUP))
      break;
    if (wl_display_dispatch_pending(display) < 0)
      break;
    if (fds[1].revents & POLLIN) {
      uint64_t expirations;
      if (read(repeat_fd, &expirations, sizeof expirations) > 0 && repeat_key)
        press(repeat_key);
    }
    if (fds[2].revents & POLLIN)
      break;  // run again: close
  }
  return 0;
}
