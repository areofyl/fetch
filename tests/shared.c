#define FETCH_CODENAME "test"
#define FETCH_ARCH "test"
#define FETCH_OS "test"
#define main fetch_program_main
#define gethostname test_gethostname
#include "../fetch.c"
#undef main
#undef gethostname

int test_gethostname(char *name, size_t len) {
  memset(name, 'h', len);
  errno = ENAMETOOLONG;
  return -1;
}

static int failures;
#define CHECK(test) do { \
  if (!(test)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #test); failures++; } \
} while (0)

static void test_info_bounds(void) {
  fetch_line_count = 0;
  for (int i = 0; i < F_COUNT; i++) field_line[i] = -1;
  current_field = -1;
  add_line("title");
  add_line("-----");

  char long_value[MAX_LINE_LEN];
  memset(long_value, 'x', sizeof(long_value) - 1);
  long_value[sizeof(long_value) - 1] = '\0';
  for (int i = 0; i < MAX_FETCH_LINES - 2; i++) {
    current_field = i == 0 ? F_UPTIME : F_MEMORY;
    add_info("Long field", "%s", long_value);
  }
  current_field = F_GPU;
  add_info("Dropped", "value");
  CHECK(fetch_line_count == MAX_FETCH_LINES);
  CHECK(field_line[F_GPU] == -1);

  box_wrap_lines();
  CHECK(fetch_line_count == MAX_FETCH_LINES);
  CHECK(field_line[F_UPTIME] == 3);
  CHECK(field_line[F_MEMORY] == -1);
  CHECK(box_width > 0 && box_width <= (MAX_LINE_LEN - 16) / 3);
  CHECK(strstr(fetch_lines[2], "\xe2\x95\xad") == fetch_lines[2]);
  CHECK(strstr(fetch_lines[MAX_FETCH_LINES - 1], "\xe2\x95\xb0") ==
        fetch_lines[MAX_FETCH_LINES - 1]);
  for (int i = 2; i < fetch_line_count; i++) {
    CHECK(memchr(fetch_lines[i], '\0', MAX_LINE_LEN) != NULL);
    CHECK(visible_width(fetch_lines[i]) == box_width + 4);
  }

  is_refresh_pass = 1;
  current_field = F_UPTIME;
  add_info("Uptime", "refreshed");
  CHECK(fetch_line_count == MAX_FETCH_LINES);
  CHECK(strstr(fetch_lines[field_line[F_UPTIME]], "refreshed") != NULL);
  CHECK(visible_width(fetch_lines[field_line[F_UPTIME]]) == box_width + 4);
  is_refresh_pass = 0;
  box_width = 0;
}

static void test_box_without_title(void) {
  config_show_title = 0;
  fetch_line_count = 0;
  for (int i = 0; i < F_COUNT; i++) field_line[i] = -1;
  current_field = F_UPTIME;
  add_info("Uptime", "initial");
  current_field = F_MEMORY;
  add_info("Memory", "initial");
  current_field = -1;

  box_wrap_lines();
  CHECK(fetch_line_count == 4);
  CHECK(strstr(fetch_lines[0], "╭") == fetch_lines[0]);
  CHECK(strstr(fetch_lines[3], "╰") == fetch_lines[3]);
  CHECK(field_line[F_UPTIME] == 1);
  CHECK(field_line[F_MEMORY] == 2);
  CHECK(strstr(fetch_lines[1], "Uptime") != NULL);
  CHECK(strstr(fetch_lines[2], "Memory") != NULL);

  is_refresh_pass = 1;
  current_field = F_UPTIME;
  add_info("Uptime", "updated");
  CHECK(strstr(fetch_lines[1], "updated") != NULL);
  CHECK(visible_width(fetch_lines[1]) == box_width + 4);
  is_refresh_pass = 0;
  current_field = -1;
  box_width = 0;
  config_show_title = 1;
}

#if !(defined(__APPLE__) && !defined(LEGACY_IOKIT))
#include <sys/stat.h>

// A fake /sys/class/power_supply the battery gatherer is pointed at, so
// devices can be connected and disconnected while a refresh is running.
static char ps_root[PATH_MAX];

static void ps_set(const char *dev, const char *file, const char *text) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", ps_root, dev);
  mkdir(path, 0700);
  snprintf(path, sizeof(path), "%s/%s/%s", ps_root, dev, file);
  FILE *fp = fopen(path, "w");
  if (fp) {
    fprintf(fp, "%s\n", text);
    fclose(fp);
  }
}

// (Re)creates a battery the way sysfs shows it. scope and model may be NULL.
static void ps_battery(const char *dev, const char *scope, const char *model,
                       int percent) {
  char pct[16];
  snprintf(pct, sizeof(pct), "%d", percent);
  ps_set(dev, "type", "Battery");
  if (scope)
    ps_set(dev, "scope", scope);
  if (model)
    ps_set(dev, "model_name", model);
  ps_set(dev, "capacity", pct);
  ps_set(dev, "status", "Discharging");
}

static void ps_remove(const char *dev) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", ps_root, dev);
  DIR *d = opendir(path);
  if (!d)
    return;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.')
      continue;
    char file[PATH_MAX];
    snprintf(file, sizeof(file), "%s/%s", path, e->d_name);
    unlink(file);
  }
  closedir(d);
  rmdir(path);
}

static void battery_start(void) {
  fetch_line_count = 0;
  for (int i = 0; i < F_COUNT; i++)
    field_line[i] = -1;
  box_width = 0;
  is_refresh_pass = 0;
  refresh_offset = 0;
  current_field = F_BATTERY;
  gather_battery();
}

static void battery_refresh(void) {
  is_refresh_pass = 1;
  current_field = F_BATTERY;
  gather_battery();
  is_refresh_pass = 0;
  current_field = -1;
}

static int line_has(int i, const char *text) {
  return strstr(fetch_lines[i], text) != NULL;
}

static int any_line_has(const char *text) {
  for (int i = 0; i < fetch_line_count; i++)
    if (line_has(i, text))
      return 1;
  return 0;
}

static void test_battery_rows(void) {
  char tmpl[] = "/tmp/fetch-ps-XXXXXX";
  if (!mkdtemp(tmpl)) {
    CHECK(0 && "mkdtemp");
    return;
  }
  snprintf(ps_root, sizeof(ps_root), "%s", tmpl);
  power_supply_dir = ps_root;

  // Every battery is listed, internal first even when a peripheral sorts
  // ahead of it by name. AC adapters are not batteries.
  ps_battery("BAT0", NULL, NULL, 88);
  ps_battery("A_mouse", "Device", "Mouse", 65);
  ps_set("AC", "type", "Mains");
  battery_start();
  CHECK(fetch_line_count == 2);
  CHECK(field_line[F_BATTERY] == 0);
  CHECK(line_has(0, "BAT0") && line_has(0, "88%"));
  CHECK(line_has(1, "Mouse") && line_has(1, "65%"));
  CHECK(!line_has(0, "Mouse"));
  ps_remove("BAT0");
  ps_remove("A_mouse");
  ps_remove("AC");

  // A peripheral disconnecting must neither leave its row stale nor let the
  // next device slide up into it; it coming back must update the same row.
  ps_battery("BAT0", "System", NULL, 88);
  ps_battery("mouse0", "Device", "Mouse", 65);
  ps_battery("pad0", "Device", "Pad", 40);
  battery_start();
  CHECK(fetch_line_count == 3);
  ps_remove("mouse0");
  ps_battery("BAT0", "System", NULL, 87);
  ps_battery("pad0", "Device", "Pad", 39);
  battery_refresh();
  CHECK(fetch_line_count == 3);
  CHECK(line_has(0, "BAT0") && line_has(0, "87%"));
  CHECK(line_has(1, "Mouse") && line_has(1, "Disconnected"));
  CHECK(!line_has(1, "65%"));
  CHECK(line_has(2, "Pad") && line_has(2, "39%"));
  CHECK(!line_has(2, "Disconnected"));
  ps_battery("mouse0", "Device", "Mouse", 64);
  battery_refresh();
  CHECK(fetch_line_count == 3);
  CHECK(line_has(1, "Mouse") && line_has(1, "64%"));
  CHECK(!line_has(1, "Disconnected"));
  CHECK(line_has(2, "Pad") && line_has(2, "39%"));
  ps_remove("BAT0");
  ps_remove("mouse0");
  ps_remove("pad0");

  // A device that connects after startup has no row. It must not take over
  // another device's row or add a line, even if it sorts before it.
  ps_battery("BAT0", "System", NULL, 88);
  ps_battery("mouse0", "Device", "Mouse", 65);
  battery_start();
  CHECK(fetch_line_count == 2);
  ps_battery("A_pad", "Device", "Pad", 40);
  battery_refresh();
  CHECK(fetch_line_count == 2);
  CHECK(line_has(0, "BAT0") && line_has(0, "88%"));
  CHECK(line_has(1, "Mouse") && line_has(1, "65%"));
  CHECK(!any_line_has("Pad"));
  ps_remove("BAT0");
  ps_remove("mouse0");
  ps_remove("A_pad");

  // The same device coming back under another sysfs name (hidpp_battery_0
  // -> hidpp_battery_1) gets its old row back.
  ps_battery("BAT0", "System", NULL, 88);
  ps_battery("hidpp_battery_0", "Device", "G502", 65);
  battery_start();
  CHECK(fetch_line_count == 2);
  ps_remove("hidpp_battery_0");
  battery_refresh();
  CHECK(line_has(1, "G502") && line_has(1, "Disconnected"));
  ps_battery("hidpp_battery_1", "Device", "G502", 60);
  battery_refresh();
  CHECK(fetch_line_count == 2);
  CHECK(line_has(1, "G502") && line_has(1, "60%"));
  CHECK(!line_has(1, "Disconnected"));
  CHECK(line_has(0, "BAT0") && line_has(0, "88%"));
  ps_remove("BAT0");
  ps_remove("hidpp_battery_1");

  // Inside the box: the rows are updated in place and the border is left alone.
  config_show_title = 0;
  ps_battery("BAT0", "System", NULL, 88);
  ps_battery("mouse0", "Device", "Mouse", 65);
  battery_start();
  box_wrap_lines();
  CHECK(fetch_line_count == 4);
  CHECK(field_line[F_BATTERY] == 1);
  ps_remove("mouse0");
  battery_refresh();
  CHECK(fetch_line_count == 4);
  CHECK(line_has(1, "BAT0") && line_has(2, "Disconnected"));
  CHECK(strstr(fetch_lines[3], "\xe2\x95\xb0") == fetch_lines[3]);
  CHECK(visible_width(fetch_lines[2]) == box_width + 4);
  box_width = 0;
  config_show_title = 1;

  // A row that was clipped off the end is not written past the last line,
  // even though its device has a new reading.
  ps_battery("mouse0", "Device", "Mouse", 65);
  battery_start();
  CHECK(fetch_line_count == 2);
  char clipped[MAX_LINE_LEN];
  snprintf(clipped, sizeof(clipped), "%s", fetch_lines[1]);
  ps_battery("mouse0", "Device", "Mouse", 50);
  fetch_line_count = 1;
  battery_refresh();
  CHECK(fetch_line_count == 1);
  CHECK(strcmp(fetch_lines[1], clipped) == 0);

  ps_remove("BAT0");
  ps_remove("mouse0");
  rmdir(ps_root);
  power_supply_dir = "/sys/class/power_supply";
}
#endif

static void test_minimal_logos(void) {
  for (int shape = 0; shape < 3; shape++) {
    logo_rows = shape == 2 ? 3 : 1;
    for (int r = 0; r < logo_rows; r++)
      strcpy(logo_data[r], shape == 1 ? "@@@" : "@");
    process_logo();
    POINT_COUNT = 0;
    config_depth = 1.0f;
    depth_user_set = 1;
    build_points();
    CHECK(POINT_COUNT > 0);
    for (int i = 0; i < POINT_COUNT; i++)
      CHECK(isfinite(PX[i]) && isfinite(PY[i]) && isfinite(PZ[i]) &&
            isfinite(NX[i]) && isfinite(NY[i]) && isfinite(NZ[i]));
  }
}

static void test_truncated_utf8(void) {
  const char truncated[] = {'A', (char)0xf0, '\0'};
  char out[32];
  char *end = emit_clipped(out, out + sizeof(out), truncated, -1);
  *end = '\0';
  CHECK(strcmp(out, truncated) == 0);
}

static void test_hostname_termination(void) {
  fetch_line_count = 0;
  gather_title();
  char expected[68];
  memset(expected, 'h', 63);
  strcpy(expected + 63, "\033[0m");
  CHECK(fetch_line_count == 2);
  CHECK(strstr(fetch_lines[0], expected) != NULL);
}

static void test_terminal_text(void) {
  fetch_line_count = 0;
  add_line("é█\033[31mred\033[0m\033]52;c;YXVkaXQ=\007\r\235");
  CHECK(strstr(fetch_lines[0], "é█\033[31mred\033[0m") != NULL);
  CHECK(strstr(fetch_lines[0], "\033]") == NULL);
  CHECK(strchr(fetch_lines[0], '\007') == NULL);
  CHECK(strchr(fetch_lines[0], '\r') == NULL);
  CHECK(strchr(fetch_lines[0], (char)0x9d) == NULL);

  current_field = F_UPTIME;
  field_line[F_UPTIME] = 0;
  is_refresh_pass = 1;
  add_info("Test\033]52;c;YXVkaXQ=\007", "%s", "\033Ppayload\033\\");
  CHECK(strstr(fetch_lines[0], "\033]") == NULL);
  CHECK(strstr(fetch_lines[0], "\033P") == NULL);
  is_refresh_pass = 0;
  current_field = -1;

  parse_shading("\033\007\235\xc0\x9b" "é█");
  CHECK(shading_count == 2);
  CHECK(strcmp(shading_chars[0], "é") == 0);
  CHECK(strcmp(shading_chars[1], "█") == 0);
}

#ifndef __APPLE__
static int gpu_tag_is(const char *driver, const char *name, int amd_apu,
                      const char *want) {
  return strcmp(classify_gpu(driver, name, amd_apu), want) == 0;
}

static void test_gpu_classification(void) {
  CHECK(gpu_tag_is("nvidia", "AD106M [GeForce RTX 4070]", -1, "Discrete"));
  CHECK(gpu_tag_is("nouveau", "NVIDIA GPU", -1, "Discrete"));
  CHECK(gpu_tag_is("radeon", "AMD Graphics", -1, ""));
  CHECK(gpu_tag_is("", "Some GPU", -1, ""));

  // AMD: when the driver answers, that takes priority over what the name suggests
  CHECK(gpu_tag_is("amdgpu", "Navi 31 [Radeon RX 7900 XTX]", 1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "Phoenix1", 0, "Discrete"));

  // AMD: the driver couldn't be asked (-1), so the name decides
  CHECK(gpu_tag_is("amdgpu", "Navi 31 [Radeon RX 7900 XTX]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "Navi 33 [Radeon RX 7600M]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "Vega 20 [Radeon Pro VII]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "Radeon PRO W7900 Graphics", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "Aldebaran/MI200 [Instinct MI210]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "Phoenix1", -1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "Rembrandt [Radeon 680M]", -1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "Radeon 780M", -1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "AMD Radeon Graphics", -1, "Integrated"));

  CHECK(gpu_tag_is("amdgpu", "AMD Graphics", -1, ""));
  CHECK(gpu_tag_is("amdgpu", "Some Graphics Card", -1, ""));
  CHECK(gpu_tag_is("amdgpu", "", -1, ""));

  // The driver query really failing: no such card, so no render node to open
  int apu = amdgpu_is_apu("card-does-not-exist", 0);
  CHECK(apu == -1);
  CHECK(gpu_tag_is("amdgpu", "Navi 31 [Radeon RX 7900 XTX]", apu, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "Phoenix1", apu, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "AMD Graphics", apu, ""));
}
#endif

static int ring_point_count(int solid) {
  logo_rows = 3;
  strcpy(logo_data[0], "MMM");
  strcpy(logo_data[1], "M M");
  strcpy(logo_data[2], "MMM");
  process_logo();
  POINT_COUNT = 0;
  config_depth = 1.0f;
  depth_user_set = 1;
  config_solid_edges = solid;
  build_points();
  config_solid_edges = 0;
  return POINT_COUNT;
}

static void test_solid_edges(void) {
  CHECK(ring_point_count(1) > ring_point_count(0));
}

#ifndef __APPLE__
static void test_pci_ids_lookup(void) {
  FILE *fp = tmpfile();
  fputs("# comment\n"
        "10de  NVIDIA Corporation\n"
        "\t1234  Other\n"
        "\t\t28e0 0001  Subsystem\n"
        "\t28e0  AD107M [GeForce RTX 4060 Max-Q / Mobile]\n"
        "8086  Intel Corporation\n"
        "\ta78b  Raptor Lake-S UHD Graphics\n"
        "C 03  Display controller\n",
        fp);
  char line[512];

  rewind(fp);
  CHECK(pci_ids_lookup(fp, 0x10de, 0x28e0, line, sizeof(line)));
  CHECK(strcmp(line, "00:00.0 VGA compatible controller: NVIDIA Corporation "
                     "AD107M [GeForce RTX 4060 Max-Q / Mobile]") == 0);
  rewind(fp);
  CHECK(pci_ids_lookup(fp, 0x8086, 0xa78b, line, sizeof(line)));
  rewind(fp);
  CHECK(!pci_ids_lookup(fp, 0x10de, 0xa78b, line, sizeof(line)));
  rewind(fp);
  CHECK(!pci_ids_lookup(fp, 0x1002, 0x28e0, line, sizeof(line)));
  fclose(fp);

  CHECK(!gpu_lookup_pci_ids("bogus", line, sizeof(line)));
}
#endif

#ifndef __APPLE__
#include <sys/stat.h>

static void write_fixture(const char *path, const char *data) {
  FILE *fp = fopen(path, "w");
  CHECK(fp != NULL);
  if (!fp)
    return;
  CHECK(fputs(data, fp) >= 0);
  CHECK(fclose(fp) == 0);
}

static void test_gpu_refresh(void) {
  char dir[] = "/tmp/fetch-gpu-XXXXXX";
  if (!mkdtemp(dir)) {
    CHECK(0);
    return;
  }
  char smi[96], total[96], used[96];
  snprintf(smi, sizeof(smi), "%s/nvidia-smi", dir);
  snprintf(total, sizeof(total), "%s/mem_info_vram_total", dir);
  snprintf(used, sizeof(used), "%s/mem_info_vram_used", dir);
  write_fixture(smi, "#!/bin/sh\necho '00000001:0A:00.0, Test GPU, 8192, 512'\n");
  CHECK(chmod(smi, 0700) == 0);
  const char *old_path = getenv("PATH");
  char *path = old_path ? strdup(old_path) : NULL;
  CHECK(setenv("PATH", dir, 1) == 0);

  gpu_count = 0;
  gpu_add("NVIDIA GPU", "Discrete", "0001:0a:00.0");
  gpu_mem_sysfs(&gpus[0], dir);
  gpu_add("AMD GPU", "Discrete", "0000:0a:00.0");
  CHECK(gpu_find("00000001:0A:00.0") == &gpus[0]);
  CHECK(gpu_find("00000000:0A:00.0") == &gpus[1]);
  CHECK(gpu_find("0002:0a:00.0") == NULL);
  gpu_nvidia();
  CHECK(gpu_count == 2 && gpus[0].vram_used == 512);

  fetch_line_count = box_width = 0;
  current_field = F_GPU;
  gpu_report(0);
  gpu_report(1);
  field_line[F_GPU] = 0;
  is_refresh_pass = 1;
  gpu_refresh();
  CHECK(gpus[0].vram_used == 512);
  write_fixture(total, "8388608\n");
  write_fixture(used, "2097152\n");
  gpu_mem_sysfs(&gpus[1], dir);
  CHECK(gpus[1].vram_used == 2);
  gpu_refresh();
  CHECK(gpus[0].vram_used == 512);
  write_fixture(used, "invalid\n");
  gpu_refresh();
  CHECK(gpus[1].vram_used == 2);
  unlink(used);
  gpu_refresh();
  CHECK(gpus[1].vram_used == 2);
  write_fixture(used, "0\n");
  write_fixture(smi, "#!/bin/sh\necho '00000001:0A:00.0, Test GPU, 8192, N/A'\n");
  gpu_refresh();
  CHECK(gpus[1].vram_used == 0);
  CHECK(gpus[0].vram_used == 512);
  CHECK(strstr(fetch_lines[0], "512 MiB/8.0 GiB") != NULL);
  CHECK(strstr(fetch_lines[1], "0 MiB/8 MiB") != NULL);
  current_field = -1;
  is_refresh_pass = 0;

  CHECK((path ? setenv("PATH", path, 1) : unsetenv("PATH")) == 0);
  free(path);
  unlink(used);
  unlink(total);
  unlink(smi);
  rmdir(dir);
}
#endif

static void test_braille_density(void) {
  // All 256 patterns, including blank, full, and dots 7/8 whose bits
  // live in the second UTF-8 byte.
  for (unsigned pattern = 0; pattern < 256; pattern++) {
    char glyph[] = {(char)0xe2, (char)(0xa0 | (pattern >> 6)),
                    (char)(0x80 | (pattern & 0x3f)), '\0'};
    int dots = 0;
    for (unsigned bit = 0; bit < 8; bit++)
      dots += (pattern >> bit) & 1;
    CHECK(char_weight_utf8(glyph) == dots / 8.0f);
  }
}

static void test_wide_shading(void) {
  parse_shading(".ア█界");
  CHECK(shading_count == 4);
  CHECK(shading_widths[0] == 1 && shading_widths[1] == 2);
  CHECK(shading_widths[2] == 1 && shading_widths[3] == 2);
  parse_shading("\xcc\x81\xe2\x80\x8d"); // combining accent and ZWJ
  CHECK(shading_count == 1 && strcmp(shading_chars[0], ".") == 0);

  parse_shading("ア");
  sub_cols = sub_rows = 1;
  anim_width = 5;
  render_height = 1;
  clear_buf();
  for (int col = 0; col < anim_width; col++) {
    zbuf[0][col] = 1;
    lumbuf[0][col] = 1;
  }
  int color, width;
  CHECK(cell_glyph(0, 3, 0, &color, &width) != NULL && width == 2);
  CHECK(cell_glyph(0, 4, 0, &color, &width) == NULL && width == 1);
  anim_width = ANIM_WIDTH;
}

int main(void) {
  setlocale(LC_CTYPE, "");
  test_braille_density();
  test_info_bounds();
  test_box_without_title();
#if !(defined(__APPLE__) && !defined(LEGACY_IOKIT))
  test_battery_rows();
#endif
  test_minimal_logos();
  test_truncated_utf8();
  test_hostname_termination();
  test_terminal_text();
#ifndef __APPLE__
  test_gpu_classification();
#endif
  test_solid_edges();
#ifndef __APPLE__
  test_pci_ids_lookup();
  test_gpu_refresh();
#endif
  test_wide_shading();
  printf("Shared unit tests: %s\n", failures ? "FAILED" : "passed");
  return failures ? 1 : 0;
}
