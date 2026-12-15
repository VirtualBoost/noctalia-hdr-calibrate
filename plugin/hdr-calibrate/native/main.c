// umbriel-hdr-pattern: full-screen HDR calibration patterns for one output.
//
// The pattern is drawn in 16 bits per channel (XBGR16161616) and tagged
// BT.2020/PQ through color-management-v1, so every pixel names an absolute
// luminance. On an HDR output Umbriel passes PQ content through without tone
// mapping, which is what makes the clipping point visible.
//
// Protocol on stdout, one line each: "ready" once the first frame is up,
// "value <nits>" after every change, then "result <nits>" (Enter) or "cancel"
// (Esc, or the compositor closing the surface). Errors print "error <message>".

#define _GNU_SOURCE

#include <errno.h>
#include <glob.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <libdisplay-info/info.h>
#include <wayland-client.h>

#include "color-management-v1-client-protocol.h"
#include "font.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

enum test_kind { TEST_PEAK, TEST_BLACK };

static const double kBlackMax = 6.5535;  // hdr_min_luminance's range in Umbriel
static const double kBlackStep = 0.0001; // smallest non-zero black level

struct output {
  struct wl_output* wl;
  char* name;
  struct wl_list link;
};

struct buffer {
  struct wl_buffer* wl;
  uint64_t* data;
  size_t size;
  int width;
  int height;
  bool busy;
};

struct app {
  struct wl_display* display;
  struct wl_registry* registry;
  struct wl_compositor* compositor;
  struct wl_shm* shm;
  struct zwlr_layer_shell_v1* layer_shell;
  struct wp_color_manager_v1* color_manager;
  struct wp_viewporter* viewporter;
  struct wp_fractional_scale_manager_v1* fractional_manager;
  struct wl_seat* seat;
  struct wl_keyboard* keyboard;
  struct wl_list outputs;

  bool cm_parametric;
  bool cm_pq;
  bool cm_bt2020;
  bool cm_perceptual;

  const char* output_name;
  enum test_kind test;
  double value;
  double pattern_nits;
  bool show_text;
  // On-screen texts; NULL uses the built-in English.
  const char* title;
  const char* goal;
  const char* keys;
  const char* unit;

  struct wl_surface* surface;
  struct zwlr_layer_surface_v1* layer_surface;
  struct wp_viewport* viewport;
  struct wp_fractional_scale_v1* fractional_scale;
  struct wp_color_management_surface_v1* color_surface;
  struct wp_image_description_v1* description;
  bool description_ready;
  bool description_failed;

  uint32_t scale120;
  int logical_width;
  int logical_height;
  bool configured;
  bool announced;
  bool dirty;
  struct buffer buffers[2];

  int repeat_fd;
  int32_t repeat_rate;
  int32_t repeat_delay;
  uint32_t repeat_key;

  bool running;
  int exit_code;
};

static void say(const char* format, ...) {
  va_list args;
  va_start(args, format);
  vprintf(format, args);
  va_end(args);
  putchar('\n');
  fflush(stdout);
}

static void finish(struct app* app, int code, const char* line) {
  say("%s", line);
  app->exit_code = code;
  app->running = false;
}

// ---- Colour ----------------------------------------------------------------

static double pq_encode(double nits) {
  const double m1 = 2610.0 / 16384.0;
  const double m2 = 2523.0 / 4096.0 * 128.0;
  const double c1 = 3424.0 / 4096.0;
  const double c2 = 2413.0 / 4096.0 * 32.0;
  const double c3 = 2392.0 / 4096.0 * 32.0;
  double y = nits / 10000.0;
  if (y <= 0.0) {
    return 0.0;
  }
  if (y > 1.0) {
    y = 1.0;
  }
  const double p = pow(y, m1);
  return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

// A neutral grey at `nits`. XBGR16161616 keeps R in the low 16 bits.
static uint64_t grey(double nits) {
  const uint64_t v = (uint64_t)llround(pq_encode(nits) * 65535.0);
  return v | (v << 16) | (v << 32) | (0xFFFFull << 48);
}

// ---- Drawing ---------------------------------------------------------------

static void fill_rect(struct buffer* buffer, int x, int y, int width, int height, uint64_t pixel) {
  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = x + width > buffer->width ? buffer->width : x + width;
  int y1 = y + height > buffer->height ? buffer->height : y + height;
  for (int row = y0; row < y1; ++row) {
    uint64_t* line = buffer->data + (size_t)row * (size_t)buffer->width;
    for (int col = x0; col < x1; ++col) {
      line[col] = pixel;
    }
  }
}

// Decodes one UTF-8 character and advances *text past it. Malformed bytes come
// back as U+FFFD, which draws as a blank.
static uint32_t utf8_next(const char** text) {
  const unsigned char* p = (const unsigned char*)*text;
  uint32_t c = p[0];
  int extra = 0;
  if (c >= 0xF0 && c < 0xF8) {
    c &= 0x07;
    extra = 3;
  } else if (c >= 0xE0) {
    c &= 0x0F;
    extra = 2;
  } else if (c >= 0xC0) {
    c &= 0x1F;
    extra = 1;
  } else if (c >= 0x80) {
    *text += 1;
    return 0xFFFD;
  }
  for (int i = 1; i <= extra; ++i) {
    if ((p[i] & 0xC0) != 0x80) {
      *text += i;
      return 0xFFFD;
    }
    c = (c << 6) | (p[i] & 0x3F);
  }
  *text += 1 + extra;
  return c;
}

static int text_width(const char* text, int scale) {
  int count = 0;
  while (*text != '\0') {
    utf8_next(&text);
    ++count;
  }
  return count * (FONT_WIDTH + 1) * scale - scale;
}

static void draw_text(struct buffer* buffer, int x, int y, int scale, const char* text, uint64_t pixel) {
  while (*text != '\0') {
    const struct font_glyph* glyph = font_glyph(utf8_next(&text));
    for (int row = -FONT_MARK_HEIGHT; row < FONT_HEIGHT; ++row) {
      const uint8_t bits = row < 0 ? glyph->mark[row + FONT_MARK_HEIGHT] : glyph->rows[row];
      for (int col = 0; col < FONT_WIDTH; ++col) {
        if (bits & (1u << (FONT_WIDTH - 1 - col))) {
          fill_rect(buffer, x + col * scale, y + row * scale, scale, scale, pixel);
        }
      }
    }
    x += (FONT_WIDTH + 1) * scale;
  }
}

static void draw_centered(struct buffer* buffer, int y, int scale, const char* text, uint64_t pixel) {
  draw_text(buffer, (buffer->width - text_width(text, scale)) / 2, y, scale, text, pixel);
}

static void format_value(const struct app* app, char* out, size_t size) {
  if (app->test == TEST_BLACK) {
    snprintf(out, size, "%.4f", app->value);
  } else {
    snprintf(out, size, "%.0f", app->value);
  }
}

static void draw_frame(struct app* app, struct buffer* buffer) {
  const int width = buffer->width;
  const int height = buffer->height;
  // A centred square covering 10% of the screen, the size HDR peak ratings use.
  const int window = (int)lround(sqrt(0.1 * (double)width * (double)height));
  const int inner = window / 3;
  const uint64_t black = grey(0.0);

  switch (app->test) {
  case TEST_PEAK:
    fill_rect(buffer, 0, 0, width, height, black);
    fill_rect(buffer, (width - window) / 2, (height - window) / 2, window, window, grey(app->pattern_nits));
    fill_rect(buffer, (width - inner) / 2, (height - inner) / 2, inner, inner, grey(app->value));
    break;
  case TEST_BLACK:
    fill_rect(buffer, 0, 0, width, height, black);
    fill_rect(buffer, (width - window) / 2, (height - window) / 2, window, window, grey(app->value));
    break;
  }

  if (!app->show_text) {
    return;
  }

  static const char* titles[] = {"Peak brightness (10% window)", "Black level"};
  static const char* goals[] = {
      "Raise the value until the inner square disappears",
      "Raise the value until the square is just visible",
  };
  const char* title = app->title != NULL ? app->title : titles[app->test];
  const char* goal = app->goal != NULL ? app->goal : goals[app->test];
  const char* help = app->keys != NULL ? app->keys
      : app->test == TEST_BLACK
      ? "Up/Down x1.25   Left/Right x1.05   PgUp/PgDn x2   Enter save   Esc cancel   H hide text"
      : "Up/Down 10   Left/Right 1   PgUp/PgDn 100   Enter save   Esc cancel   H hide text";

  char number[32];
  char value_line[160];
  format_value(app, number, sizeof(number));
  snprintf(value_line, sizeof(value_line), "%s %s", number, app->unit != NULL ? app->unit : "nits");

  const int unit = height / 540 > 1 ? height / 540 : 1;
  const int title_scale = unit * 2;
  const int value_scale = unit * 4;
  const int goal_scale = unit * 2;
  const int help_scale = unit;
  const int top = (int)(height * 0.76);
  const int y_title = top;
  const int y_value = y_title + (FONT_HEIGHT + 4) * title_scale;
  const int y_goal = y_value + (FONT_HEIGHT + 4) * value_scale;
  const int y_help = y_goal + (FONT_HEIGHT + 5) * goal_scale;

  // Text stays dim near black, so it does not flood the eye during the black test.
  const uint64_t ink = grey(app->test == TEST_BLACK ? 8.0 : 120.0);
  draw_centered(buffer, y_title, title_scale, title, ink);
  draw_centered(buffer, y_value, value_scale, value_line, ink);
  draw_centered(buffer, y_goal, goal_scale, goal, ink);
  draw_centered(buffer, y_help, help_scale, help, ink);
}

// ---- Buffers ---------------------------------------------------------------

static void buffer_release(void* data, struct wl_buffer* wl_buffer) {
  (void)wl_buffer;
  struct buffer* buffer = data;
  buffer->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

static void buffer_destroy(struct buffer* buffer) {
  if (buffer->wl != NULL) {
    wl_buffer_destroy(buffer->wl);
  }
  if (buffer->data != NULL) {
    munmap(buffer->data, buffer->size);
  }
  *buffer = (struct buffer){0};
}

static bool buffer_create(struct app* app, struct buffer* buffer, int width, int height) {
  const int stride = width * 8;
  const size_t size = (size_t)stride * (size_t)height;
  const int fd = memfd_create("umbriel-hdr-pattern", MFD_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return false;
  }
  void* data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    close(fd);
    return false;
  }
  struct wl_shm_pool* pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
  buffer->wl = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XBGR16161616);
  wl_shm_pool_destroy(pool);
  close(fd);
  buffer->data = data;
  buffer->size = size;
  buffer->width = width;
  buffer->height = height;
  buffer->busy = false;
  wl_buffer_add_listener(buffer->wl, &buffer_listener, buffer);
  return true;
}

static void render(struct app* app) {
  if (!app->configured || !app->description_ready) {
    return;
  }
  const int width = (int)lround(app->logical_width * app->scale120 / 120.0);
  const int height = (int)lround(app->logical_height * app->scale120 / 120.0);

  struct buffer* buffer = NULL;
  for (int i = 0; i < 2; ++i) {
    struct buffer* candidate = &app->buffers[i];
    if (candidate->busy) {
      continue;
    }
    if (candidate->wl != NULL && (candidate->width != width || candidate->height != height)) {
      buffer_destroy(candidate);
    }
    if (candidate->wl == NULL && !buffer_create(app, candidate, width, height)) {
      finish(app, 2, "error cannot allocate a frame buffer");
      return;
    }
    buffer = candidate;
    break;
  }
  if (buffer == NULL) {
    return; // Both in flight; the next release redraws.
  }

  draw_frame(app, buffer);
  if (app->viewport != NULL) {
    wp_viewport_set_destination(app->viewport, app->logical_width, app->logical_height);
  }
  wl_surface_attach(app->surface, buffer->wl, 0, 0);
  wl_surface_damage_buffer(app->surface, 0, 0, width, height);
  wl_surface_commit(app->surface);
  buffer->busy = true;
  app->dirty = false;

  if (!app->announced) {
    app->announced = true;
    say("ready");
  }
}

// ---- Input -----------------------------------------------------------------

static bool adjust(struct app* app, uint32_t key) {
  const double before = app->value;
  if (app->test == TEST_BLACK) {
    double factor = 0.0;
    switch (key) {
    case KEY_UP: factor = 1.25; break;
    case KEY_DOWN: factor = 1.0 / 1.25; break;
    case KEY_RIGHT: factor = 1.05; break;
    case KEY_LEFT: factor = 1.0 / 1.05; break;
    case KEY_PAGEUP: factor = 2.0; break;
    case KEY_PAGEDOWN: factor = 0.5; break;
    default: return false;
    }
    if (factor > 1.0) {
      // Multiplying leaves zero at zero, and a tiny value would crawl; step up first.
      app->value = app->value < kBlackStep ? kBlackStep : app->value * factor;
      const double stepped = before + kBlackStep;
      if (app->value < stepped && before >= kBlackStep) {
        app->value = stepped;
      }
    } else {
      app->value *= factor;
      if (app->value < kBlackStep) {
        app->value = 0.0;
      }
    }
    if (app->value > kBlackMax) {
      app->value = kBlackMax;
    }
    app->value = round(app->value * 10000.0) / 10000.0;
  } else {
    double step = 0.0;
    switch (key) {
    case KEY_UP: step = 10.0; break;
    case KEY_DOWN: step = -10.0; break;
    case KEY_RIGHT: step = 1.0; break;
    case KEY_LEFT: step = -1.0; break;
    case KEY_PAGEUP: step = 100.0; break;
    case KEY_PAGEDOWN: step = -100.0; break;
    default: return false;
    }
    app->value = round(app->value + step);
    if (app->value < 1.0) {
      app->value = 1.0;
    }
    if (app->value > 10000.0) {
      app->value = 10000.0;
    }
  }
  if (app->value != before) {
    char number[32];
    format_value(app, number, sizeof(number));
    say("value %s", number);
    app->dirty = true;
  }
  return true;
}

static void disarm_repeat(struct app* app) {
  app->repeat_key = 0;
  const struct itimerspec off = {0};
  timerfd_settime(app->repeat_fd, 0, &off, NULL);
}

static void arm_repeat(struct app* app, uint32_t key) {
  if (app->repeat_rate <= 0) {
    return;
  }
  app->repeat_key = key;
  const long interval_ns = 1000000000L / app->repeat_rate;
  const struct itimerspec spec = {
      .it_interval = {.tv_sec = interval_ns / 1000000000L, .tv_nsec = interval_ns % 1000000000L},
      .it_value = {.tv_sec = app->repeat_delay / 1000, .tv_nsec = (long)(app->repeat_delay % 1000) * 1000000L},
  };
  timerfd_settime(app->repeat_fd, 0, &spec, NULL);
}

static void keyboard_keymap(void* data, struct wl_keyboard* keyboard, uint32_t format, int32_t fd, uint32_t size) {
  (void)data;
  (void)keyboard;
  (void)format;
  (void)size;
  close(fd); // Raw evdev codes are enough for arrows, Enter, Esc and H.
}

static void keyboard_enter(
    void* data, struct wl_keyboard* keyboard, uint32_t serial, struct wl_surface* surface, struct wl_array* keys
) {
  (void)data;
  (void)keyboard;
  (void)serial;
  (void)surface;
  (void)keys;
}

static void keyboard_leave(void* data, struct wl_keyboard* keyboard, uint32_t serial, struct wl_surface* surface) {
  (void)keyboard;
  (void)serial;
  (void)surface;
  disarm_repeat(data);
}

static void keyboard_key(
    void* data, struct wl_keyboard* keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state
) {
  (void)keyboard;
  (void)serial;
  (void)time;
  struct app* app = data;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
    if (key == app->repeat_key) {
      disarm_repeat(app);
    }
    return;
  }
  switch (key) {
  case KEY_ENTER:
  case KEY_KPENTER: {
    char number[32];
    char line[48];
    format_value(app, number, sizeof(number));
    snprintf(line, sizeof(line), "result %s", number);
    finish(app, 0, line);
    return;
  }
  case KEY_ESC:
    finish(app, 1, "cancel");
    return;
  case KEY_H:
    app->show_text = !app->show_text;
    app->dirty = true;
    return;
  default:
    if (adjust(app, key)) {
      arm_repeat(app, key);
    }
  }
}

static void keyboard_modifiers(
    void* data, struct wl_keyboard* keyboard, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked,
    uint32_t group
) {
  (void)data;
  (void)keyboard;
  (void)serial;
  (void)depressed;
  (void)latched;
  (void)locked;
  (void)group;
}

static void keyboard_repeat_info(void* data, struct wl_keyboard* keyboard, int32_t rate, int32_t delay) {
  (void)keyboard;
  struct app* app = data;
  app->repeat_rate = rate;
  app->repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void seat_capabilities(void* data, struct wl_seat* seat, uint32_t capabilities) {
  struct app* app = data;
  const bool has_keyboard = (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
  if (has_keyboard && app->keyboard == NULL) {
    app->keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(app->keyboard, &keyboard_listener, app);
  } else if (!has_keyboard && app->keyboard != NULL) {
    wl_keyboard_release(app->keyboard);
    app->keyboard = NULL;
  }
}

static void seat_name(void* data, struct wl_seat* seat, const char* name) {
  (void)data;
  (void)seat;
  (void)name;
}

static const struct wl_seat_listener seat_listener = {.capabilities = seat_capabilities, .name = seat_name};

// ---- Outputs ---------------------------------------------------------------

static void output_geometry(
    void* data, struct wl_output* output, int32_t x, int32_t y, int32_t physical_width, int32_t physical_height,
    int32_t subpixel, const char* make, const char* model, int32_t transform
) {
  (void)data;
  (void)output;
  (void)x;
  (void)y;
  (void)physical_width;
  (void)physical_height;
  (void)subpixel;
  (void)make;
  (void)model;
  (void)transform;
}

static void output_mode(
    void* data, struct wl_output* output, uint32_t flags, int32_t width, int32_t height, int32_t refresh
) {
  (void)data;
  (void)output;
  (void)flags;
  (void)width;
  (void)height;
  (void)refresh;
}

static void output_done(void* data, struct wl_output* output) {
  (void)data;
  (void)output;
}

static void output_scale(void* data, struct wl_output* output, int32_t factor) {
  (void)data;
  (void)output;
  (void)factor;
}

static void output_name(void* data, struct wl_output* wl_output, const char* name) {
  (void)wl_output;
  struct output* output = data;
  free(output->name);
  output->name = strdup(name);
}

static void output_description(void* data, struct wl_output* output, const char* description) {
  (void)data;
  (void)output;
  (void)description;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

// ---- Colour management -----------------------------------------------------

static void cm_intent(void* data, struct wp_color_manager_v1* manager, uint32_t intent) {
  (void)manager;
  struct app* app = data;
  if (intent == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) {
    app->cm_perceptual = true;
  }
}

static void cm_feature(void* data, struct wp_color_manager_v1* manager, uint32_t feature) {
  (void)manager;
  struct app* app = data;
  if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) {
    app->cm_parametric = true;
  }
}

static void cm_tf(void* data, struct wp_color_manager_v1* manager, uint32_t tf) {
  (void)manager;
  struct app* app = data;
  if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ) {
    app->cm_pq = true;
  }
}

static void cm_primaries(void* data, struct wp_color_manager_v1* manager, uint32_t primaries) {
  (void)manager;
  struct app* app = data;
  if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020) {
    app->cm_bt2020 = true;
  }
}

static void cm_done(void* data, struct wp_color_manager_v1* manager) {
  (void)data;
  (void)manager;
}

static const struct wp_color_manager_v1_listener color_manager_listener = {
    .supported_intent = cm_intent,
    .supported_feature = cm_feature,
    .supported_tf_named = cm_tf,
    .supported_primaries_named = cm_primaries,
    .done = cm_done,
};

static void description_failed(
    void* data, struct wp_image_description_v1* description, uint32_t cause, const char* message
) {
  (void)description;
  (void)cause;
  struct app* app = data;
  app->description_failed = true;
  say("error image description failed: %s", message);
}

static void description_ready(void* data, struct wp_image_description_v1* description, uint32_t identity) {
  (void)description;
  (void)identity;
  struct app* app = data;
  app->description_ready = true;
  app->dirty = true;
}

static const struct wp_image_description_v1_listener description_listener = {
    .failed = description_failed,
    .ready = description_ready,
};

// ---- Layer surface ---------------------------------------------------------

static void layer_configure(
    void* data, struct zwlr_layer_surface_v1* surface, uint32_t serial, uint32_t width, uint32_t height
) {
  struct app* app = data;
  zwlr_layer_surface_v1_ack_configure(surface, serial);
  if (width == 0 || height == 0) {
    return;
  }
  app->logical_width = (int)width;
  app->logical_height = (int)height;
  app->configured = true;
  app->dirty = true;
}

static void layer_closed(void* data, struct zwlr_layer_surface_v1* surface) {
  (void)surface;
  finish(data, 1, "cancel");
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

static void preferred_scale(void* data, struct wp_fractional_scale_v1* scale, uint32_t scale120) {
  (void)scale;
  struct app* app = data;
  if (scale120 != app->scale120) {
    app->scale120 = scale120;
    app->dirty = true;
  }
}

static const struct wp_fractional_scale_v1_listener fractional_listener = {.preferred_scale = preferred_scale};

// ---- Registry --------------------------------------------------------------

static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static void registry_global(
    void* data, struct wl_registry* registry, uint32_t name, const char* interface, uint32_t version
) {
  struct app* app = data;
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    app->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, min_u32(version, 4));
  } else if (strcmp(interface, wl_shm_interface.name) == 0) {
    app->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
    app->layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, min_u32(version, 4));
  } else if (strcmp(interface, wp_color_manager_v1_interface.name) == 0) {
    app->color_manager = wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1);
    wp_color_manager_v1_add_listener(app->color_manager, &color_manager_listener, app);
  } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
    app->viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
  } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
    app->fractional_manager = wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1);
  } else if (strcmp(interface, wl_seat_interface.name) == 0 && app->seat == NULL) {
    app->seat = wl_registry_bind(registry, name, &wl_seat_interface, min_u32(version, 7));
    wl_seat_add_listener(app->seat, &seat_listener, app);
  } else if (strcmp(interface, wl_output_interface.name) == 0 && version >= 4) {
    struct output* output = calloc(1, sizeof(*output));
    output->wl = wl_registry_bind(registry, name, &wl_output_interface, 4);
    wl_output_add_listener(output->wl, &output_listener, output);
    wl_list_insert(&app->outputs, &output->link);
  }
}

static void registry_global_remove(void* data, struct wl_registry* registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

// ---- EDID ------------------------------------------------------------------

// Prints the monitor's own HDR static metadata as JSON, so the plugin can show
// what the EDID claims next to the calibrated values.
static int print_edid(const char* connector) {
  char pattern[256];
  snprintf(pattern, sizeof(pattern), "/sys/class/drm/card*-%s/edid", connector);
  glob_t matches;
  if (glob(pattern, 0, NULL, &matches) != 0 || matches.gl_pathc == 0) {
    say("error no EDID for %s", connector);
    return 2;
  }
  FILE* file = fopen(matches.gl_pathv[0], "rb");
  globfree(&matches);
  if (file == NULL) {
    say("error cannot read the EDID of %s", connector);
    return 2;
  }
  uint8_t blob[32768];
  const size_t size = fread(blob, 1, sizeof(blob), file);
  fclose(file);

  struct di_info* info = di_info_parse_edid(blob, size);
  if (info == NULL) {
    say("error cannot parse the EDID of %s", connector);
    return 2;
  }
  const struct di_hdr_static_metadata* hdr = di_info_get_hdr_static_metadata(info);
  say(
      "{\"pq\":%s,\"max\":%.0f,\"max_average\":%.0f,\"min\":%.4f}", hdr->pq ? "true" : "false",
      hdr->desired_content_max_luminance, hdr->desired_content_max_frame_avg_luminance,
      hdr->desired_content_min_luminance
  );
  di_info_destroy(info);
  return 0;
}

// ---- Main ------------------------------------------------------------------

static void usage(void) {
  fprintf(
      stderr,
      "usage: umbriel-hdr-pattern --output <connector> --test <peak|black> [--value <nits>] [--pattern <nits>]\n"
      "                           [--title <text>] [--goal <text>] [--keys <text>] [--unit <text>]\n"
      "       umbriel-hdr-pattern --edid <connector>\n"
      "The texts are UTF-8 and replace the built-in English on screen.\n"
  );
}

static int run(struct app* app) {
  app->display = wl_display_connect(NULL);
  if (app->display == NULL) {
    say("error cannot connect to the Wayland display");
    return 2;
  }
  wl_list_init(&app->outputs);
  app->registry = wl_display_get_registry(app->display);
  wl_registry_add_listener(app->registry, &registry_listener, app);
  wl_display_roundtrip(app->display); // globals
  wl_display_roundtrip(app->display); // output names, colour-manager features

  if (app->compositor == NULL || app->shm == NULL || app->layer_shell == NULL) {
    say("error the compositor lacks wl_compositor, wl_shm or wlr-layer-shell");
    return 2;
  }
  if (app->color_manager == NULL || !app->cm_parametric || !app->cm_pq || !app->cm_bt2020) {
    say("error the compositor cannot take BT.2020/PQ surfaces (color-management-v1)");
    return 2;
  }

  struct output* target = NULL;
  struct output* output;
  wl_list_for_each(output, &app->outputs, link) {
    if (output->name != NULL && strcmp(output->name, app->output_name) == 0) {
      target = output;
    }
  }
  if (target == NULL) {
    say("error no output named %s", app->output_name);
    return 2;
  }

  app->repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  app->repeat_rate = 25;
  app->repeat_delay = 400;
  app->scale120 = 120;

  app->surface = wl_compositor_create_surface(app->compositor);
  if (app->viewporter != NULL && app->fractional_manager != NULL) {
    app->viewport = wp_viewporter_get_viewport(app->viewporter, app->surface);
    app->fractional_scale = wp_fractional_scale_manager_v1_get_fractional_scale(app->fractional_manager, app->surface);
    wp_fractional_scale_v1_add_listener(app->fractional_scale, &fractional_listener, app);
  }

  struct wp_image_description_creator_params_v1* creator =
      wp_color_manager_v1_create_parametric_creator(app->color_manager);
  wp_image_description_creator_params_v1_set_tf_named(creator, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
  wp_image_description_creator_params_v1_set_primaries_named(creator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
  app->description = wp_image_description_creator_params_v1_create(creator);
  wp_image_description_v1_add_listener(app->description, &description_listener, app);
  while (!app->description_ready && !app->description_failed) {
    if (wl_display_dispatch(app->display) < 0) {
      say("error the Wayland connection broke");
      return 2;
    }
  }
  if (app->description_failed) {
    return 2;
  }
  app->color_surface = wp_color_manager_v1_get_surface(app->color_manager, app->surface);
  wp_color_management_surface_v1_set_image_description(
      app->color_surface, app->description, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL
  );

  app->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      app->layer_shell, app->surface, target->wl, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "umbriel-hdr-pattern"
  );
  zwlr_layer_surface_v1_add_listener(app->layer_surface, &layer_listener, app);
  zwlr_layer_surface_v1_set_anchor(
      app->layer_surface,
      ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
          | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT
  );
  zwlr_layer_surface_v1_set_exclusive_zone(app->layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      app->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
  );
  wl_surface_commit(app->surface);

  app->running = true;
  const int display_fd = wl_display_get_fd(app->display);
  while (app->running) {
    if (app->dirty) {
      render(app);
    }
    while (wl_display_prepare_read(app->display) != 0) {
      wl_display_dispatch_pending(app->display);
    }
    wl_display_flush(app->display);
    struct pollfd fds[2] = {{.fd = display_fd, .events = POLLIN}, {.fd = app->repeat_fd, .events = POLLIN}};
    if (poll(fds, 2, -1) < 0) {
      wl_display_cancel_read(app->display);
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (fds[0].revents & POLLIN) {
      wl_display_read_events(app->display);
    } else {
      wl_display_cancel_read(app->display);
    }
    if (fds[0].revents & (POLLERR | POLLHUP)) {
      finish(app, 2, "error the Wayland connection broke");
      break;
    }
    if (wl_display_dispatch_pending(app->display) < 0) {
      finish(app, 2, "error the Wayland connection broke");
      break;
    }
    if (fds[1].revents & POLLIN) {
      uint64_t expirations = 0;
      if (read(app->repeat_fd, &expirations, sizeof(expirations)) > 0 && app->repeat_key != 0) {
        adjust(app, app->repeat_key);
      }
    }
  }

  // Take the pattern down before exiting, so the screen does not linger at 10000 nits.
  zwlr_layer_surface_v1_destroy(app->layer_surface);
  wl_surface_destroy(app->surface);
  wl_display_roundtrip(app->display);
  wl_display_disconnect(app->display);
  return app->exit_code;
}

int main(int argc, char** argv) {
  struct app app = {.test = TEST_PEAK, .value = -1.0, .pattern_nits = 10000.0, .show_text = true};
  const char* edid = NULL;

  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    const char* next = i + 1 < argc ? argv[i + 1] : NULL;
    if (next == NULL) {
      usage();
      return 2;
    }
    if (strcmp(arg, "--output") == 0) {
      app.output_name = next;
    } else if (strcmp(arg, "--edid") == 0) {
      edid = next;
    } else if (strcmp(arg, "--test") == 0) {
      if (strcmp(next, "peak") == 0) {
        app.test = TEST_PEAK;
      } else if (strcmp(next, "black") == 0) {
        app.test = TEST_BLACK;
      } else {
        usage();
        return 2;
      }
    } else if (strcmp(arg, "--value") == 0) {
      app.value = strtod(next, NULL);
    } else if (strcmp(arg, "--pattern") == 0) {
      app.pattern_nits = strtod(next, NULL);
    } else if (strcmp(arg, "--title") == 0) {
      app.title = next;
    } else if (strcmp(arg, "--goal") == 0) {
      app.goal = next;
    } else if (strcmp(arg, "--keys") == 0) {
      app.keys = next;
    } else if (strcmp(arg, "--unit") == 0) {
      app.unit = next;
    } else {
      usage();
      return 2;
    }
    ++i;
  }

  if (edid != NULL) {
    return print_edid(edid);
  }
  if (app.output_name == NULL) {
    usage();
    return 2;
  }
  if (app.value < 0.0) {
    app.value = app.test == TEST_BLACK ? 0.0 : 400.0;
  }
  if (app.test == TEST_BLACK) {
    app.value = app.value > kBlackMax ? kBlackMax : app.value;
  } else {
    app.value = app.value < 1.0 ? 1.0 : (app.value > 10000.0 ? 10000.0 : round(app.value));
  }
  return run(&app);
}
